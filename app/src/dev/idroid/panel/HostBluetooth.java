// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.annotation.SuppressLint;
import android.app.Activity;
import android.bluetooth.BluetoothA2dp;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothClass;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothHeadset;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanResult;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.os.Process;
import android.os.SystemClock;
import android.system.Os;
import android.util.Log;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArraySet;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Android Bluetooth control-plane bridge exposed exclusively over a private
 * app-sandbox Unix stream socket ({@code <home>/bt.sock}, mapped inside the guest
 * to {@code /private/var/run/idroid-bt.sock}).
 *
 * <p>Uses standard Android SDK Bluetooth APIs (classic and BLE discovery, bonding,
 * A2DP/HFP profile connection tracking, and adapter state) with no root or
 * hidden-API dependencies, and streams updates to guest {@code idroid-bt}.
 */
final class HostBluetooth {
    private static final String TAG = "iDroidBt";
    static final int REQUEST = 42;
    private static final String ASKED = "bluetooth-asked";
    private static final long DISCOVERY_TTL_MS = 90_000L;
    private static final int MAX_CACHED_DEVICES = 128;

    private static final ExecutorService ASYNC_TX = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "bt-async-tx");
        t.setDaemon(true);
        return t;
    });

    private static HostBluetooth instance;

    static File socketPath(Context c) {
        return new File(Kernel.home(c), "bt.sock");
    }

    static synchronized HostBluetooth getInstance(Context context) {
        if (instance == null) {
            instance = new HostBluetooth(context.getApplicationContext());
        }
        return instance;
    }

    static boolean granted(Context c) {
        if (Build.VERSION.SDK_INT < 31) return true;
        return c.checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED
                && c.checkSelfPermission(Manifest.permission.BLUETOOTH_SCAN) == PackageManager.PERMISSION_GRANTED;
    }

    /**
     * Asks for Android 12+ Bluetooth permissions once, remembering denial in panel preferences.
     * If granted later in Android Settings, start/onPermissionResult picks them up automatically.
     */
    static void ask(Activity a) {
        if (Build.VERSION.SDK_INT < 31 || granted(a)) return;
        android.content.SharedPreferences prefs = a.getSharedPreferences("panel", Context.MODE_PRIVATE);
        if (prefs.getBoolean(ASKED, false)) return;
        prefs.edit().putBoolean(ASKED, true).apply();
        a.requestPermissions(new String[] {
                Manifest.permission.BLUETOOTH_CONNECT,
                Manifest.permission.BLUETOOTH_SCAN,
        }, REQUEST);
    }

    static synchronized void onPermissionResult(Context context) {
        if (instance == null) return;
        instance.refreshAfterPermissionChange();
    }

    /** Reconciles Bluetooth permissions and bonded state when returning from Android Settings. */
    static void onResume(Context context) {
        HostBluetooth inst = instance;
        if (inst == null || !inst.running) return;
        boolean nowConnect = inst.hasConnectPermission();
        if (nowConnect && !inst.lastConnectGranted) {
            inst.lastConnectGranted = true;
            inst.refreshAfterPermissionChange();
        } else if (!nowConnect) {
            inst.lastConnectGranted = false;
        } else {
            refreshFromHost();
        }
    }

    static synchronized void start(Context context) {
        getInstance(context).begin();
    }

    static synchronized void stop() {
        if (instance != null) {
            instance.shutdown();
        }
    }

    static final class BtDevInfo {
        static final int CONN_ACL = 1;
        static final int CONN_HFP = 2;
        static final int CONN_A2DP = 4;

        final String mac;
        volatile String name = "";
        volatile int type = BluetoothDevice.DEVICE_TYPE_CLASSIC;
        volatile int btClass = 0x0408; // Audio/Video Hands-free default
        volatile boolean bonded;
        volatile boolean connected;
        volatile int connMask;
        volatile int rssi = -60;
        volatile long lastBroadcastMs;
        volatile long lastSeenMs;

        BtDevInfo(String mac) {
            this.mac = mac;
            this.lastSeenMs = SystemClock.elapsedRealtime();
        }
    }

    private final Context context;
    private final BluetoothAdapter adapter;
    private final ConcurrentHashMap<String, BtDevInfo> deviceTable = new ConcurrentHashMap<>();
    private final Object serverLock = new Object();
    private final Object scanLock = new Object();
    private final CopyOnWriteArraySet<ClientWriter> subscribers = new CopyOnWriteArraySet<>();

    private volatile boolean running;
    private volatile int sessionGen;
    private volatile File boundSocketFile;
    private volatile boolean receiverRegistered;
    private volatile BluetoothProfile a2dpProxy;
    private volatile BluetoothProfile headsetProxy;
    private volatile long lastBondedRefreshMs;
    private volatile long lastClassicDiscoveryMs;
    private volatile long lastHostRefreshMs;
    private volatile boolean lastConnectGranted;
    private LocalSocket listenOwner;
    private LocalServerSocket server;
    private Thread acceptThread;
    private volatile ScanCallback activeScan;
    private volatile boolean bridgeOwnedClassicDiscovery;
    private volatile boolean discoverySessionActive;

    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override
        @SuppressLint("MissingPermission")
        public void onReceive(Context ctx, Intent intent) {
            if (!running || intent == null || intent.getAction() == null) return;
            String action = intent.getAction();
            if (BluetoothAdapter.ACTION_STATE_CHANGED.equals(action)) {
                int st = intent.getIntExtra(BluetoothAdapter.EXTRA_STATE, BluetoothAdapter.STATE_OFF);
                if (st == BluetoothAdapter.STATE_ON) {
                    refreshBondedDevices(true);
                    broadcastAdapterState();
                    for (BtDevInfo d : deviceTable.values()) {
                        broadcastDevice(d);
                    }
                } else if (st == BluetoothAdapter.STATE_OFF || st == BluetoothAdapter.STATE_TURNING_OFF) {
                    synchronized (scanLock) {
                        activeScan = null;
                        bridgeOwnedClassicDiscovery = false;
                        discoverySessionActive = false;
                    }
                    broadcastScanState(false);
                    for (BtDevInfo d : deviceTable.values()) {
                        if (d.connected || d.connMask != 0) {
                            d.connMask = 0;
                            d.connected = false;
                            broadcastDevice(d);
                        }
                    }
                    broadcastAdapterState();
                }
                return;
            }
            if (BluetoothAdapter.ACTION_DISCOVERY_FINISHED.equals(action)) {
                boolean emitStopped = false;
                synchronized (scanLock) {
                    bridgeOwnedClassicDiscovery = false;
                    if (discoverySessionActive && activeScan == null) {
                        discoverySessionActive = false;
                        emitStopped = true;
                    }
                }
                if (emitStopped) {
                    broadcastScanState(false);
                }
                return;
            }
            if (BluetoothAdapter.ACTION_LOCAL_NAME_CHANGED.equals(action)
                    || BluetoothAdapter.ACTION_SCAN_MODE_CHANGED.equals(action)) {
                broadcastAdapterState();
                return;
            }
            BluetoothDevice dev = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE);
            if (dev == null) return;
            if (BluetoothDevice.ACTION_NAME_CHANGED.equals(action)) {
                BtDevInfo info = upsertDevice(dev, null, null);
                if (info != null) {
                    broadcastDevice(info);
                }
                return;
            }
            if (BluetoothDevice.ACTION_FOUND.equals(action)) {
                int rssi = intent.getShortExtra(BluetoothDevice.EXTRA_RSSI, (short) -65);
                String mac = dev.getAddress() != null ? dev.getAddress().toUpperCase(Locale.US) : null;
                BtDevInfo prev = mac != null ? deviceTable.get(mac) : null;
                String prevName = prev != null ? prev.name : "";
                boolean prevBonded = prev != null && prev.bonded;
                int prevConnMask = prev != null ? prev.connMask : 0;
                int prevCls = prev != null ? prev.btClass : 0;
                BtDevInfo info = upsertDevice(dev, rssi, null);
                if (info != null) {
                    long now = SystemClock.elapsedRealtime();
                    boolean metaChanged = (prev == null) || !prevName.equals(info.name)
                            || (prevBonded != info.bonded) || (prevConnMask != info.connMask)
                            || (prevCls != info.btClass);
                    if (metaChanged || (now - info.lastBroadcastMs) >= 5000L) {
                        broadcastDevice(info);
                    }
                }
            } else if (BluetoothDevice.ACTION_BOND_STATE_CHANGED.equals(action)) {
                lastBondedRefreshMs = 0L;
                int bondState = intent.getIntExtra(BluetoothDevice.EXTRA_BOND_STATE, BluetoothDevice.BOND_NONE);
                BtDevInfo info = upsertDevice(dev, null, bondState == BluetoothDevice.BOND_NONE ? Integer.valueOf(0) : null);
                if (info != null) {
                    broadcastDevice(info);
                }
            } else if (BluetoothDevice.ACTION_ACL_CONNECTED.equals(action)) {
                lastBondedRefreshMs = 0L;
                int nextMask = BtDevInfo.CONN_ACL | queryProfileMask(dev);
                BtDevInfo info = upsertDevice(dev, null, Integer.valueOf(nextMask));
                if (info != null) {
                    broadcastDevice(info);
                }
            } else if (BluetoothDevice.ACTION_ACL_DISCONNECTED.equals(action)) {
                lastBondedRefreshMs = 0L;
                int transport = intent.getIntExtra("android.bluetooth.device.extra.TRANSPORT",
                        BluetoothDevice.TRANSPORT_AUTO);
                int pm = (transport == BluetoothDevice.TRANSPORT_LE) ? queryProfileMask(dev) : 0;
                int nextMask = pm != 0 ? (BtDevInfo.CONN_ACL | pm) : 0;
                BtDevInfo info = upsertDevice(dev, null, Integer.valueOf(nextMask));
                if (info != null) broadcastDevice(info);
            } else if (BluetoothA2dp.ACTION_CONNECTION_STATE_CHANGED.equals(action)
                    || BluetoothHeadset.ACTION_CONNECTION_STATE_CHANGED.equals(action)) {
                int bit = BluetoothA2dp.ACTION_CONNECTION_STATE_CHANGED.equals(action)
                        ? BtDevInfo.CONN_A2DP : BtDevInfo.CONN_HFP;
                int st = intent.getIntExtra(BluetoothProfile.EXTRA_STATE, -1);
                if (st == BluetoothProfile.STATE_CONNECTED || st == BluetoothProfile.STATE_DISCONNECTED) {
                    lastBondedRefreshMs = 0L;
                    int pm = queryProfileMask(dev);
                    if (st == BluetoothProfile.STATE_CONNECTED) {
                        pm |= bit;
                    } else {
                        pm &= ~bit;
                    }
                    BtDevInfo existing = deviceTable.get(dev.getAddress());
                    int aclBit = (existing != null) ? (existing.connMask & BtDevInfo.CONN_ACL) : 0;
                    int nextMask = pm != 0 ? (BtDevInfo.CONN_ACL | pm) : aclBit;
                    BtDevInfo info = upsertDevice(dev, null, Integer.valueOf(nextMask));
                    if (info != null) broadcastDevice(info);
                }
            }
        }
    };

    HostBluetooth(Context context) {
        this.context = context.getApplicationContext();
        BluetoothManager bm = this.context.getSystemService(BluetoothManager.class);
        this.adapter = bm != null ? bm.getAdapter() : BluetoothAdapter.getDefaultAdapter();
    }

    void begin() {
        File targetPath = socketPath(context);
        final int gen;
        LocalServerSocket boundServer = null;
        Thread t = null;
        synchronized (serverLock) {
            if (running && targetPath.equals(boundSocketFile) && targetPath.exists() && server != null) {
                return;
            }
            closeUnixServerLocked();
            running = true;
            gen = ++sessionGen;
            File parent = targetPath.getParentFile();
            if (parent != null) parent.mkdirs();
            targetPath.delete();
            new File(Kernel.home(context), "root/private/var/run/idroid-bt.sock").delete();
            LocalSocket owner = new LocalSocket(LocalSocket.SOCKET_STREAM);
            try {
                owner.bind(new LocalSocketAddress(targetPath.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
                try { Os.chmod(targetPath.getPath(), 0600); } catch (Throwable ignored) { }
                Os.listen(owner.getFileDescriptor(), 32);
                boundServer = new LocalServerSocket(owner.getFileDescriptor());
                listenOwner = owner;
                server = boundServer;
                boundSocketFile = targetPath;
                final LocalServerSocket acceptServer = boundServer;
                t = new Thread(() -> acceptLoop(targetPath, acceptServer, gen), "bt-unix-bridge");
                acceptThread = t;
            } catch (Exception e) {
                Log.w(TAG, "Cannot bind bt.sock at " + targetPath, e);
                closeQuietly(owner);
                boundSocketFile = null;
            }
        }
        lastConnectGranted = hasConnectPermission();
        deviceTable.clear();
        lastBondedRefreshMs = 0L;
        registerReceiverIfNeeded();
        initProfileProxies();
        refreshBondedDevices(true);
        if (t != null) t.start();
    }

    /**
     * Asynchronously reconciles host Bluetooth adapter power and bonded/connected devices
     * on foreground resume, debounced to avoid redundant work.
     */
    static void refreshFromHost() {
        HostBluetooth inst = instance;
        if (inst == null || !inst.running) return;
        final int gen = inst.sessionGen;
        long now = SystemClock.elapsedRealtime();
        if (now - inst.lastHostRefreshMs < 1000L) return;
        inst.lastHostRefreshMs = now;
        new Thread(() -> {
            if (!inst.running || inst.sessionGen != gen) return;
            try {
                inst.refreshBondedDevices(true);
                if (!inst.running || inst.sessionGen != gen) return;
                inst.broadcastAdapterState();
            } catch (Throwable ignored) {
            }
        }, "bt-host-sync").start();
    }

    void shutdown() {
        synchronized (serverLock) {
            if (!running) return;
            running = false;
            sessionGen++;
            closeUnixServerLocked();
        }
        stopDiscoveryAndBle();
        closeProfileProxies();
        for (ClientWriter w : subscribers) {
            w.close();
        }
        subscribers.clear();
        if (receiverRegistered) {
            receiverRegistered = false;
            try { context.unregisterReceiver(receiver); } catch (Throwable ignored) { }
        }
        deviceTable.clear();
        lastBondedRefreshMs = 0L;
        lastClassicDiscoveryMs = 0L;
        lastHostRefreshMs = 0L;
    }

    private void closeUnixServerLocked() {
        LocalServerSocket ss = server;
        server = null;
        LocalSocket lo = listenOwner;
        listenOwner = null;
        File bf = boundSocketFile;
        boundSocketFile = null;
        Thread at = acceptThread;
        acceptThread = null;
        if (ss != null) {
            try { ss.close(); } catch (IOException ignored) { }
        }
        closeQuietly(lo);
        if (bf != null) bf.delete();
        if (at != null) at.interrupt();
    }

    private static void closeQuietly(LocalSocket s) {
        if (s != null) {
            try { s.close(); } catch (IOException ignored) { }
        }
    }

    private void registerReceiverIfNeeded() {
        if (receiverRegistered) return;
        IntentFilter f = new IntentFilter();
        f.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
        f.addAction(BluetoothAdapter.ACTION_DISCOVERY_FINISHED);
        f.addAction(BluetoothAdapter.ACTION_LOCAL_NAME_CHANGED);
        f.addAction(BluetoothAdapter.ACTION_SCAN_MODE_CHANGED);
        f.addAction(BluetoothDevice.ACTION_FOUND);
        f.addAction(BluetoothDevice.ACTION_NAME_CHANGED);
        f.addAction(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
        f.addAction(BluetoothDevice.ACTION_ACL_CONNECTED);
        f.addAction(BluetoothDevice.ACTION_ACL_DISCONNECTED);
        f.addAction(BluetoothA2dp.ACTION_CONNECTION_STATE_CHANGED);
        f.addAction(BluetoothHeadset.ACTION_CONNECTION_STATE_CHANGED);
        try {
            if (Build.VERSION.SDK_INT >= 33) {
                context.registerReceiver(receiver, f, Context.RECEIVER_EXPORTED);
            } else {
                context.registerReceiver(receiver, f);
            }
            receiverRegistered = true;
        } catch (Throwable t) {
            Log.w(TAG, "bt receiver register failed", t);
        }
    }

    private void refreshAfterPermissionChange() {
        if (!running) return;
        lastConnectGranted = hasConnectPermission();
        if (lastConnectGranted) {
            initProfileProxies();
            lastBondedRefreshMs = 0L;
            refreshBondedDevices(true);
        }
        broadcastAdapterState();
        pruneStaleDevices();
        for (BtDevInfo info : deviceTable.values()) {
            broadcastDevice(info);
        }
    }

    private void closeProfileProxies() {
        BluetoothProfile a2dp = a2dpProxy;
        a2dpProxy = null;
        BluetoothProfile hfp = headsetProxy;
        headsetProxy = null;
        if (adapter == null) return;
        if (a2dp != null) {
            try { adapter.closeProfileProxy(BluetoothProfile.A2DP, a2dp); } catch (Throwable ignored) { }
        }
        if (hfp != null) {
            try { adapter.closeProfileProxy(BluetoothProfile.HEADSET, hfp); } catch (Throwable ignored) { }
        }
    }

    private void initProfileProxies() {
        if (adapter == null || !running) return;
        BluetoothProfile.ServiceListener l = new BluetoothProfile.ServiceListener() {
            @Override
            public void onServiceConnected(int profile, BluetoothProfile proxy) {
                if (!running) {
                    try { adapter.closeProfileProxy(profile, proxy); } catch (Throwable ignored) { }
                    return;
                }
                if (profile == BluetoothProfile.A2DP) a2dpProxy = proxy;
                else if (profile == BluetoothProfile.HEADSET) headsetProxy = proxy;
                refreshBondedDevices(true);
                for (BtDevInfo d : deviceTable.values()) {
                    if (d.connected) broadcastDevice(d);
                }
            }

            @Override
            public void onServiceDisconnected(int profile) {
                if (profile == BluetoothProfile.A2DP) a2dpProxy = null;
                else if (profile == BluetoothProfile.HEADSET) headsetProxy = null;
            }
        };
        try {
            if (a2dpProxy == null) adapter.getProfileProxy(context, l, BluetoothProfile.A2DP);
            if (headsetProxy == null) adapter.getProfileProxy(context, l, BluetoothProfile.HEADSET);
        } catch (Throwable ignored) {
        }
    }

    private boolean hasConnectPermission() {
        if (Build.VERSION.SDK_INT < 31) return true;
        return context.checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED;
    }

    private boolean hasScanPermission() {
        if (Build.VERSION.SDK_INT >= 31) {
            return context.checkSelfPermission(Manifest.permission.BLUETOOTH_SCAN) == PackageManager.PERMISSION_GRANTED;
        }
        if (Build.VERSION.SDK_INT >= 29) {
            return context.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED;
        }
        return context.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED
                || context.checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION) == PackageManager.PERMISSION_GRANTED;
    }

    private boolean isEffectiveEnabled() {
        return adapter != null && adapter.isEnabled();
    }

    @SuppressLint("MissingPermission")
    private boolean isDiscoverable() {
        if (adapter == null || !adapter.isEnabled() || !hasConnectPermission()) return false;
        try {
            return adapter.getScanMode() == BluetoothAdapter.SCAN_MODE_CONNECTABLE_DISCOVERABLE;
        } catch (Throwable ignored) {
            return false;
        }
    }

    @SuppressLint("MissingPermission")
    private int queryProfileMask(BluetoothDevice dev) {
        int mask = 0;
        if (hasConnectPermission()) {
            try {
                BluetoothProfile a2dp = a2dpProxy;
                if (a2dp != null && a2dp.getConnectionState(dev) == BluetoothProfile.STATE_CONNECTED) {
                    mask |= BtDevInfo.CONN_A2DP;
                }
                BluetoothProfile hfp = headsetProxy;
                if (hfp != null && hfp.getConnectionState(dev) == BluetoothProfile.STATE_CONNECTED) {
                    mask |= BtDevInfo.CONN_HFP;
                }
            } catch (Throwable ignored) {
            }
        }
        return mask;
    }

    @SuppressLint("MissingPermission")
    private BtDevInfo upsertDevice(BluetoothDevice dev, Integer rssiOverride, Integer connMaskOverride) {
        if (dev == null || dev.getAddress() == null) return null;
        String mac = dev.getAddress().toUpperCase(Locale.US);
        BtDevInfo info = deviceTable.computeIfAbsent(mac, BtDevInfo::new);
        info.lastSeenMs = SystemClock.elapsedRealtime();
        if (rssiOverride != null) info.rssi = rssiOverride;
        if (hasConnectPermission()) {
            try {
                String n = sanitize(dev.getName());
                if (!n.isEmpty()) info.name = n;
            } catch (Throwable ignored) {
            }
            try {
                info.type = dev.getType();
            } catch (Throwable ignored) {
            }
            try {
                info.bonded = (dev.getBondState() == BluetoothDevice.BOND_BONDED);
            } catch (Throwable ignored) {
            }
            try {
                BluetoothClass bc = dev.getBluetoothClass();
                if (bc != null) {
                    int dc = bc.getDeviceClass();
                    if (dc != 0) info.btClass = dc;
                }
            } catch (Throwable ignored) {
            }
        }
        if (connMaskOverride != null) {
            info.connMask = connMaskOverride;
        } else if (info.bonded) {
            int pm = queryProfileMask(dev);
            info.connMask = pm != 0 ? (BtDevInfo.CONN_ACL | pm) : (info.connMask & BtDevInfo.CONN_ACL);
        }
        info.connected = (info.connMask != 0);
        if (info.name.isEmpty() && !info.bonded) {
            deviceTable.remove(mac);
            return null;
        }
        if (info.name.isEmpty()) {
            info.name = mac;
        }
        if (deviceTable.size() > MAX_CACHED_DEVICES) {
            pruneStaleDevices();
        }
        return info;
    }

    private void pruneStaleDevices() {
        long now = SystemClock.elapsedRealtime();
        for (BtDevInfo d : deviceTable.values()) {
            if (!d.bonded && !d.connected && (now - d.lastSeenMs) > DISCOVERY_TTL_MS) {
                deviceTable.remove(d.mac, d);
            }
        }
        while (deviceTable.size() > MAX_CACHED_DEVICES) {
            BtDevInfo oldest = null;
            for (BtDevInfo d : deviceTable.values()) {
                if (d.bonded || d.connected) continue;
                if (oldest == null || d.lastSeenMs < oldest.lastSeenMs) {
                    oldest = d;
                }
            }
            if (oldest == null) break;
            deviceTable.remove(oldest.mac, oldest);
        }
    }

    private void refreshBondedDevices() {
        refreshBondedDevices(false);
    }

    @SuppressLint("MissingPermission")
    private void refreshBondedDevices(boolean force) {
        if (adapter == null || !adapter.isEnabled() || !hasConnectPermission()) return;
        long now = SystemClock.elapsedRealtime();
        if (!force && lastBondedRefreshMs != 0L && (now - lastBondedRefreshMs) < 3000L) {
            return;
        }
        lastBondedRefreshMs = now;
        try {
            Set<BluetoothDevice> bonded = adapter.getBondedDevices();
            if (bonded != null) {
                for (BluetoothDevice d : bonded) {
                    upsertDevice(d, null, null);
                }
            }
            BluetoothProfile a2dp = a2dpProxy;
            if (a2dp != null) {
                List<BluetoothDevice> c1 = a2dp.getConnectedDevices();
                if (c1 != null) {
                    for (BluetoothDevice d : c1) {
                        upsertDevice(d, null, Integer.valueOf(BtDevInfo.CONN_ACL | BtDevInfo.CONN_A2DP | queryProfileMask(d)));
                    }
                }
            }
            BluetoothProfile hfp = headsetProxy;
            if (hfp != null) {
                List<BluetoothDevice> c2 = hfp.getConnectedDevices();
                if (c2 != null) {
                    for (BluetoothDevice d : c2) {
                        upsertDevice(d, null, Integer.valueOf(BtDevInfo.CONN_ACL | BtDevInfo.CONN_HFP | queryProfileMask(d)));
                    }
                }
            }
        } catch (Throwable ignored) {
        }
    }

    private String formatDevFields(BtDevInfo d) {
        return d.mac + " " + (d.bonded ? 1 : 0) + " " + d.connMask + " "
                + Integer.toHexString(d.btClass) + " " + d.rssi + " " + sanitize(d.name);
    }

    private void broadcastAdapterState() {
        boolean enabled = isEffectiveEnabled();
        boolean disc = isDiscoverable();
        String name = getAdapterName();
        String msg = "EVENT_ADAPTER " + (enabled ? 1 : 0) + " " + (disc ? 1 : 0) + " " + name;
        for (ClientWriter w : subscribers) w.send(msg);
    }

    private void broadcastScanState(boolean scanning) {
        String msg = "EVENT_SCAN_STATE " + (scanning ? 1 : 0);
        for (ClientWriter w : subscribers) w.send(msg);
    }

    private void broadcastDevice(BtDevInfo d) {
        d.lastBroadcastMs = SystemClock.elapsedRealtime();
        String msg = "EVENT_DEV " + formatDevFields(d);
        for (ClientWriter w : subscribers) w.send(msg);
    }

    @SuppressLint("MissingPermission")
    private String getAdapterName() {
        if (adapter != null && adapter.isEnabled() && hasConnectPermission()) {
            try {
                String n = sanitize(adapter.getName());
                if (!n.isEmpty()) return n;
            } catch (Throwable ignored) {
            }
        }
        return "iPhone";
    }

    private void acceptLoop(File sockFile, LocalServerSocket ss, int gen) {
        Log.i(TAG, "Bluetooth Unix bridge listening on " + sockFile);
        final int myUid = Process.myUid();
        while (running && sessionGen == gen) {
            LocalSocket client;
            try {
                client = ss.accept();
            } catch (IOException e) {
                break;
            }
            if (client == null) continue;
            try {
                if (client.getPeerCredentials().getUid() != myUid) {
                    closeQuietly(client);
                    continue;
                }
            } catch (IOException e) {
                closeQuietly(client);
                continue;
            }
            new Thread(() -> handleClient(client), "bt-client").start();
        }
    }

    private void handleClient(LocalSocket client) {
        ClientWriter writer = new ClientWriter(client);
        try {
            InputStream rawIn = client.getInputStream();
            while (running) {
                String line = readAsciiLine(rawIn);
                if (line == null) break;
                line = line.trim();
                if (line.isEmpty()) continue;
                dispatch(line, writer);
            }
        } catch (IOException ignored) {
        } finally {
            if (subscribers.remove(writer) && subscribers.isEmpty()) {
                stopDiscoveryAndBle();
            }
            writer.close();
        }
    }

    private static String readAsciiLine(InputStream in) throws IOException {
        StringBuilder sb = new StringBuilder(128);
        int b;
        while ((b = in.read()) != -1) {
            if (b == '\n') return sb.toString();
            if (b != '\r') sb.append((char) b);
        }
        return sb.length() > 0 ? sb.toString() : null;
    }

    @SuppressLint("MissingPermission")
    private void dispatch(String line, ClientWriter out) {
        String[] parts = line.split("\\s+");
        String cmd = parts[0];
        if ("STATE".equals(cmd)) {
            boolean present = adapter != null;
            boolean enabled = isEffectiveEnabled();
            out.send("OK STATE " + (present ? 1 : 0) + " " + (enabled ? 1 : 0) + " "
                    + (hasConnectPermission() ? 1 : 0) + " " + (hasScanPermission() ? 1 : 0) + " "
                    + (isDiscoverable() ? 1 : 0) + " " + getAdapterName());
            return;
        }
        if ("LOCAL_ADDR".equals(cmd)) {
            out.send("OK LOCAL_ADDR " + resolveLocalAddress());
            return;
        }
        if ("SUBSCRIBE".equals(cmd)) {
            subscribers.add(out);
            refreshBondedDevices();
            pruneStaleDevices();
            out.send("OK SUBSCRIBE");
            out.send("EVENT_LOCAL_ADDR " + resolveLocalAddress());
            out.send("EVENT_ADAPTER " + (isEffectiveEnabled() ? 1 : 0) + " "
                    + (isDiscoverable() ? 1 : 0) + " " + getAdapterName());
            for (BtDevInfo d : deviceTable.values()) {
                out.send("EVENT_DEV " + formatDevFields(d));
            }
            out.send("EVENT_SYNC_DONE");
            return;
        }
        if ("UNSUBSCRIBE".equals(cmd)) {
            if (subscribers.remove(out) && subscribers.isEmpty()) {
                stopDiscoveryAndBle();
            }
            out.send("OK UNSUBSCRIBE");
            return;
        }
        if ("SET_POWER".equals(cmd) && parts.length >= 2) {
            boolean wantOn = "1".equals(parts[1]);
            if (adapter == null) {
                out.send("ERR NO_ADAPTER");
                return;
            }
            if (adapter.isEnabled() == wantOn) {
                if (!wantOn) stopDiscoveryAndBle();
                out.send("OK SET_POWER");
                return;
            }
            if (!hasConnectPermission()) {
                out.send("ERR PERM_DENIED");
                return;
            }
            if (Build.VERSION.SDK_INT >= 33) {
                out.send("ERR UNSUPPORTED");
                return;
            }
            boolean accepted = false;
            try {
                accepted = wantOn ? adapter.enable() : adapter.disable();
            } catch (Throwable ignored) {
            }
            if (accepted) {
                if (!wantOn) stopDiscoveryAndBle();
                out.send("OK SET_POWER");
            } else {
                out.send("ERR UNSUPPORTED");
            }
            return;
        }
        if ("SET_DISCOVERABLE".equals(cmd)) {
            // Standard Android SDK does not allow silent scan-mode changes without a user consent dialog.
            out.send("ERR UNSUPPORTED");
            return;
        }
        if (adapter == null || !isEffectiveEnabled()) {
            if ("DEVICES".equals(cmd)) {
                out.send("OK DEVICES");
                return;
            }
            out.send("ERR BT_OFF");
            return;
        }
        if ("DEVICES".equals(cmd)) {
            refreshBondedDevices();
            pruneStaleDevices();
            for (BtDevInfo d : deviceTable.values()) {
                out.send("DEV " + formatDevFields(d));
            }
            out.send("OK DEVICES");
        } else if ("SCAN_START".equals(cmd)) {
            if (!hasScanPermission()) {
                out.send("ERR PERM_DENIED");
                return;
            }
            refreshBondedDevices();
            pruneStaleDevices();
            boolean started = false;
            long now = SystemClock.elapsedRealtime();
            synchronized (scanLock) {
                try {
                    if (adapter.isDiscovering()) {
                        started = true;
                    } else if (lastClassicDiscoveryMs == 0L || (now - lastClassicDiscoveryMs) >= 30000L) {
                        if (adapter.startDiscovery()) {
                            lastClassicDiscoveryMs = now;
                            bridgeOwnedClassicDiscovery = true;
                            started = true;
                        }
                    }
                } catch (Throwable ignored) {
                }
                if (startBleScanLocked()) {
                    started = true;
                }
                if (started) {
                    discoverySessionActive = true;
                }
            }
            out.send(started ? "OK SCAN_START" : "ERR SCAN_FAILED");
        } else if ("SCAN_STOP".equals(cmd)) {
            stopDiscoveryAndBle();
            out.send("OK SCAN_STOP");
        } else if ("CONNECT".equals(cmd) && parts.length >= 2) {
            if (!hasConnectPermission()) {
                out.send("ERR PERM_DENIED");
                return;
            }
            connectClassicDevice(parts[1].toUpperCase(Locale.US), out);
        } else if ("PAIR".equals(cmd) && parts.length >= 2) {
            if (!hasConnectPermission()) {
                out.send("ERR PERM_DENIED");
                return;
            }
            pairDevice(parts[1].toUpperCase(Locale.US), out);
        } else if ("UNPAIR".equals(cmd) && parts.length >= 2) {
            // Standard Android SDK has no public removeBond API.
            out.send("ERR UNSUPPORTED");
        } else if ("DISCONNECT".equals(cmd) && parts.length >= 2) {
            // Standard Android SDK has no public profile disconnect API.
            out.send("ERR UNSUPPORTED");
        } else {
            out.send("ERR UNSUPPORTED");
        }
    }

    @SuppressLint("MissingPermission")
    private String resolveLocalAddress() {
        if (adapter != null && hasConnectPermission()) {
            try {
                String addr = adapter.getAddress();
                if (addr != null && addr.length() == 17 && !"02:00:00:00:00:00".equals(addr)) {
                    return addr.toUpperCase(Locale.US);
                }
            } catch (Throwable ignored) {
            }
        }
        return "02:00:00:00:00:02";
    }

    @SuppressLint("MissingPermission")
    private void pairDevice(String mac, ClientWriter out) {
        try {
            lastBondedRefreshMs = 0L;
            BluetoothDevice dev = adapter.getRemoteDevice(mac);
            boolean ok = dev.getBondState() == BluetoothDevice.BOND_BONDED || dev.createBond();
            BtDevInfo info = upsertDevice(dev, null, null);
            if (info != null) broadcastDevice(info);
            out.send(ok ? ("OK PAIR " + mac) : ("ERR PAIR " + mac));
        } catch (Throwable t) {
            out.send("ERR PAIR " + sanitize(t.getMessage()));
        }
    }

    @SuppressLint("MissingPermission")
    private void connectClassicDevice(String mac, ClientWriter out) {
        try {
            lastBondedRefreshMs = 0L;
            BluetoothDevice dev = adapter.getRemoteDevice(mac);
            BtDevInfo info = upsertDevice(dev, null, null);
            if (dev.getBondState() == BluetoothDevice.BOND_NONE) {
                boolean ok = dev.createBond();
                if (info != null) broadcastDevice(info);
                out.send(ok ? ("OK PAIR " + mac) : ("ERR PAIR " + mac));
                return;
            }
            if (info != null) {
                int profileMask = queryProfileMask(dev);
                int aclBit = info.connMask & BtDevInfo.CONN_ACL;
                info.connMask = profileMask | aclBit;
                info.connected = info.connMask != 0;
                broadcastDevice(info);
            }
            // Standard Android SDK has no public API to force-connect profiles on a bonded device.
            out.send("ERR UNSUPPORTED");
        } catch (Throwable t) {
            out.send("ERR CONNECT " + sanitize(t.getMessage()));
        }
    }

    @SuppressLint("MissingPermission")
    private boolean startBleScanLocked() {
        if (activeScan != null) return true;
        if (adapter == null || !adapter.isEnabled() || !hasScanPermission()) return false;
        BluetoothLeScanner scanner = adapter.getBluetoothLeScanner();
        if (scanner == null) return false;
        final int gen = sessionGen;
        ScanCallback cb = new ScanCallback() {
            @Override
            public void onScanResult(int callbackType, ScanResult result) {
                if (!running || sessionGen != gen || activeScan != this) return;
                if (result == null || result.getDevice() == null) return;
                BluetoothDevice dev = result.getDevice();
                String name = hasConnectPermission() ? sanitize(dev.getName()) : "";
                if (name.isEmpty() && result.getScanRecord() != null) {
                    name = sanitize(result.getScanRecord().getDeviceName());
                }
                if (!name.isEmpty()) {
                    String mac = dev.getAddress().toUpperCase(Locale.US);
                    boolean existed = deviceTable.containsKey(mac);
                    BtDevInfo info = deviceTable.computeIfAbsent(mac, BtDevInfo::new);
                    boolean nameChanged = !name.equals(info.name);
                    info.name = name;
                    info.rssi = result.getRssi();
                    info.lastSeenMs = SystemClock.elapsedRealtime();
                    if (info.type == BluetoothDevice.DEVICE_TYPE_CLASSIC) {
                        info.type = BluetoothDevice.DEVICE_TYPE_LE;
                    }
                    if (deviceTable.size() > MAX_CACHED_DEVICES) {
                        pruneStaleDevices();
                    }
                    long now = info.lastSeenMs;
                    if (!existed || nameChanged || (now - info.lastBroadcastMs) >= 5000L) {
                        broadcastDevice(info);
                    }
                }
            }

            @Override
            public void onScanFailed(int errorCode) {
                Log.w(TAG, "BLE scan failed: errorCode=" + errorCode);
                boolean emitStopped = false;
                synchronized (scanLock) {
                    if (sessionGen != gen || activeScan != this) return;
                    activeScan = null;
                    if (discoverySessionActive && !isClassicDiscovering()) {
                        discoverySessionActive = false;
                        bridgeOwnedClassicDiscovery = false;
                        emitStopped = true;
                    }
                }
                if (emitStopped) {
                    broadcastScanState(false);
                }
            }
        };
        activeScan = cb;
        try {
            scanner.startScan(cb);
            return true;
        } catch (Throwable ignored) {
            activeScan = null;
            return false;
        }
    }

    @SuppressLint("MissingPermission")
    private boolean isClassicDiscovering() {
        if (adapter == null || !adapter.isEnabled() || !hasScanPermission()) return false;
        try {
            return adapter.isDiscovering();
        } catch (Throwable ignored) {
            return false;
        }
    }

    @SuppressLint("MissingPermission")
    private void stopBleScanLocked() {
        ScanCallback cb = activeScan;
        activeScan = null;
        if (cb != null && adapter != null && adapter.isEnabled() && hasScanPermission()) {
            BluetoothLeScanner scanner = adapter.getBluetoothLeScanner();
            if (scanner != null) {
                try { scanner.stopScan(cb); } catch (Throwable ignored) { }
            }
        }
    }

    @SuppressLint("MissingPermission")
    private void stopDiscoveryAndBle() {
        synchronized (scanLock) {
            discoverySessionActive = false;
            boolean cancelClassic = bridgeOwnedClassicDiscovery;
            bridgeOwnedClassicDiscovery = false;
            if (cancelClassic && adapter != null && hasScanPermission()) {
                try {
                    if (adapter.isDiscovering()) adapter.cancelDiscovery();
                } catch (Throwable ignored) {
                }
            }
            stopBleScanLocked();
        }
    }

    private static String sanitize(String s) {
        if (s == null) return "";
        return s.replace('\r', ' ').replace('\n', ' ').trim();
    }

    private static final class ClientWriter {
        private final LocalSocket sock;
        private final OutputStream out;
        private volatile boolean closed;

        ClientWriter(LocalSocket sock) {
            this.sock = sock;
            OutputStream o = null;
            try {
                o = sock.getOutputStream();
            } catch (IOException ignored) {
            }
            this.out = o;
        }

        void send(String line) {
            if (closed || out == null) return;
            ASYNC_TX.execute(() -> {
                if (closed) return;
                synchronized (this) {
                    if (closed) return;
                    try {
                        out.write((line + "\n").getBytes(StandardCharsets.UTF_8));
                        out.flush();
                    } catch (IOException e) {
                        close();
                    }
                }
            });
        }

        void close() {
            closed = true;
            closeQuietly(sock);
        }
    }
}
