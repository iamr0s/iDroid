// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.annotation.SuppressLint;
import android.bluetooth.BluetoothA2dp;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothClass;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattDescriptor;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothHeadset;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.BluetoothServerSocket;
import android.bluetooth.BluetoothSocket;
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
import android.os.Looper;
import android.os.ParcelUuid;
import android.os.Parcelable;
import android.os.Process;
import android.os.SystemClock;
import android.system.Os;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArraySet;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Android Bluetooth control plane and RFCOMM/GATT bridge exposed exclusively over a private
 * app-sandbox Unix stream socket ({@code <root>/private/var/run/idroid-bt.sock}).
 *
 * <p>Routes radio power, zero-popup discoverability, Classic/BLE discovery, pairing/unpairing,
 * SDP UUID fetch, A2DP/HFP profile connection, and hardware MAC resolution through
 * {@link HostPrivilege} (Direct Root -> Shizuku -> Standard Android SDK fallback), and bridges
 * Classic Bluetooth iAP2 RFCOMM streams to guest {@code idroid-bt}.
 */
final class HostBluetooth {
    private static final String TAG = "iDroidBt";

    private static final UUID CCCD_UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb");
    private static final UUID IAP2_ACCESSORY_UUID = UUID.fromString("00000000-deca-fade-deca-deafdecacaff");
    private static final UUID IAP2_UUID = UUID.fromString("00000000-deca-fade-deca-deafdecacafe");
    private static final UUID IAP2_V2_SERVER_UUID = UUID.fromString("02030302-1d19-415f-86f2-22a2106a0a77");
    private static final UUID IAP2_V2_ACCESSORY_UUID = UUID.fromString("02030302-1d19-415f-86f2-22a2106a0a78");
    private static final UUID CARPLAY_UUID = UUID.fromString("2d8d2466-e14d-451c-88bc-7301abea291a");
    private static final UUID CARPLAY_ALT_UUID = UUID.fromString("ffcacade-afde-cade-defa-cade00000000");
    private static final UUID XCERTPLAY_UUID = UUID.fromString("2c042b0a-7f57-4c0a-afcf-1762af70257c");
    private static final UUID SPP_UUID = UUID.fromString("00001101-0000-1000-8000-00805f9b34fb");

    private static final long USER_PAIRING_WINDOW_MS = 45_000L;
    private static final String PREFS_CARPLAY = "idroid_carplay";
    private static final String KEY_KNOWN_CARPLAY_MACS = "known_carplay_macs";

    private static boolean isCarPlayUuid(UUID u) {
        return IAP2_ACCESSORY_UUID.equals(u)
                || IAP2_UUID.equals(u)
                || IAP2_V2_SERVER_UUID.equals(u)
                || IAP2_V2_ACCESSORY_UUID.equals(u)
                || CARPLAY_UUID.equals(u)
                || CARPLAY_ALT_UUID.equals(u)
                || XCERTPLAY_UUID.equals(u);
    }

    private static final ExecutorService ASYNC_TX = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "bt-async-tx");
        t.setDaemon(true);
        return t;
    });

    private static HostBluetooth instance;

    static File socketPath(Context c) {
        return new File(Kernel.home(c), "bt.sock");
    }

    static void cancelDiscoveryIfActive() {
        HostBluetooth cur;
        synchronized (HostBluetooth.class) {
            cur = instance;
        }
        if (cur != null) cur.stopDiscoveryAndBle();
    }

    static synchronized HostBluetooth getInstance(Context context) {
        if (instance == null) {
            instance = new HostBluetooth(context.getApplicationContext());
        }
        return instance;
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
        final String mac;
        volatile String name = "";
        volatile int type = BluetoothDevice.DEVICE_TYPE_CLASSIC;
        volatile int btClass = 0x0408; // Audio/Video Hands-free default
        volatile boolean bonded;
        volatile boolean connected;
        volatile boolean carplay;
        volatile int rssi = -60;
        volatile long lastBroadcastMs;

        BtDevInfo(String mac) {
            this.mac = mac;
        }
    }

    private static final class ClaimedInboundSocket {
        final BluetoothSocket socket;
        final long seq;

        ClaimedInboundSocket(BluetoothSocket socket, long seq) {
            this.socket = socket;
            this.seq = seq;
        }
    }

    private final Context context;
    private final BluetoothAdapter adapter;
    private final AtomicInteger nextHandle = new AtomicInteger(1);
    private final AtomicLong inboundSeqGen = new AtomicLong(1L);
    private final ConcurrentHashMap<String, BtDevInfo> deviceTable = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<Integer, RfcommSession> rfcommSessions = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<String, BluetoothSocket> activeRawSockets = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<String, LocalSocket> activeRawLocalSockets = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<String, BluetoothSocket> inboundRfcommSockets = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<BluetoothSocket, Long> inboundSocketSeqs = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<String, Long> userInitiatedPairMacs = new ConcurrentHashMap<>();
    private final Set<String> inboundIap2Peers = ConcurrentHashMap.newKeySet();
    private final Set<String> knownCarPlayPeers = ConcurrentHashMap.newKeySet();
    private final Object inboundLock = new Object();
    private final Object serverLock = new Object();
    private final ConcurrentHashMap<Integer, GattSession> gattSessions = new ConcurrentHashMap<>();
    private final CopyOnWriteArraySet<ClientWriter> subscribers = new CopyOnWriteArraySet<>();

    private volatile boolean running;
    private volatile int sessionGen;
    private volatile File boundSocketFile;
    private volatile boolean receiverRegistered;
    private volatile Boolean virtualPowerOverride;
    private volatile BluetoothProfile a2dpProxy;
    private volatile BluetoothProfile headsetProxy;
    private volatile long lastBondedRefreshMs;
    private volatile long lastClassicDiscoveryMs;
    private volatile BluetoothServerSocket iap2ServerSocket;
    private volatile BluetoothServerSocket iap2V2ServerSocket;
    private volatile BluetoothServerSocket carplayServerSocket;
    private LocalSocket listenOwner;
    private LocalServerSocket server;
    private Thread acceptThread;
    private volatile ClientWriter lastBleClient;
    private volatile ScanCallback activeScan;

    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override
        @SuppressLint("MissingPermission")
        public void onReceive(Context ctx, Intent intent) {
            if (intent == null || intent.getAction() == null) return;
            String action = intent.getAction();
            if (BluetoothAdapter.ACTION_STATE_CHANGED.equals(action)) {
                int st = intent.getIntExtra(BluetoothAdapter.EXTRA_STATE, BluetoothAdapter.STATE_OFF);
                if (st == BluetoothAdapter.STATE_ON) {
                    virtualPowerOverride = null;
                    refreshBondedDevices(true);
                    startRfcommServersIfNeeded();
                    broadcastAdapterState();
                    for (BtDevInfo d : deviceTable.values()) {
                        broadcastDevice(d);
                    }
                } else if (st == BluetoothAdapter.STATE_OFF || st == BluetoothAdapter.STATE_TURNING_OFF) {
                    if (st == BluetoothAdapter.STATE_OFF) {
                        virtualPowerOverride = null;
                    }
                    stopRfcommServers();
                    for (BtDevInfo d : deviceTable.values()) {
                        if (d.connected) {
                            d.connected = false;
                            broadcastDevice(d);
                        }
                    }
                    broadcastAdapterState();
                }
                return;
            }
            if (BluetoothAdapter.ACTION_LOCAL_NAME_CHANGED.equals(action)) {
                broadcastAdapterState();
                return;
            }
            BluetoothDevice dev = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE);
            if (dev == null) return;
            if (BluetoothDevice.ACTION_PAIRING_REQUEST.equals(action)) {
                String mac = dev.getAddress() != null ? dev.getAddress().toUpperCase(Locale.US) : null;
                if (mac != null && isRecentUserInitiatedPairing(mac)) {
                    boolean confirmed = HostPrivilege.setBluetoothPairingConfirmation(adapter, dev, true);
                    Log.i(TAG, "Auto-confirm user-initiated BT pairing for " + mac + ": " + confirmed);
                }
                return;
            }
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
                boolean prevConn = prev != null && prev.connected;
                boolean prevCarplay = prev != null && prev.carplay;
                int prevCls = prev != null ? prev.btClass : 0;
                BtDevInfo info = upsertDevice(dev, rssi, null);
                if (info != null) {
                    long now = SystemClock.elapsedRealtime();
                    boolean metaChanged = (prev == null) || !prevName.equals(info.name)
                            || (prevBonded != info.bonded) || (prevConn != info.connected)
                            || (prevCarplay != info.carplay) || (prevCls != info.btClass);
                    if (metaChanged || (now - info.lastBroadcastMs) >= 5000L) {
                        broadcastDevice(info);
                    }
                }
            } else if (BluetoothDevice.ACTION_BOND_STATE_CHANGED.equals(action)) {
                lastBondedRefreshMs = 0L;
                int bondState = intent.getIntExtra(BluetoothDevice.EXTRA_BOND_STATE, BluetoothDevice.BOND_NONE);
                String mac = dev.getAddress() != null ? dev.getAddress().toUpperCase(Locale.US) : null;
                if (mac != null && bondState != BluetoothDevice.BOND_BONDING) {
                    userInitiatedPairMacs.remove(mac);
                }
                BtDevInfo info = upsertDevice(dev, null, bondState == BluetoothDevice.BOND_NONE ? Boolean.FALSE : null);
                if (info != null) {
                    if (bondState == BluetoothDevice.BOND_BONDED && !info.carplay) {
                        HostPrivilege.fetchBluetoothUuidsWithSdp(adapter, dev);
                    }
                    broadcastDevice(info);
                }
            } else if (BluetoothDevice.ACTION_ACL_CONNECTED.equals(action)) {
                lastBondedRefreshMs = 0L;
                BtDevInfo info = upsertDevice(dev, null, Boolean.TRUE);
                if (info != null) {
                    if (!info.carplay && (hasConnectPermission() || HostPrivilege.isAvailable())) {
                        HostPrivilege.fetchBluetoothUuidsWithSdp(adapter, dev);
                    }
                    broadcastDevice(info);
                }
            } else if (BluetoothDevice.ACTION_ACL_DISCONNECTED.equals(action)) {
                lastBondedRefreshMs = 0L;
                int transport = intent.getIntExtra("android.bluetooth.device.extra.TRANSPORT", BluetoothDevice.TRANSPORT_AUTO);
                boolean stillConn = (transport == BluetoothDevice.TRANSPORT_LE) && checkDeviceConnected(dev);
                BtDevInfo info = upsertDevice(dev, null, stillConn ? Boolean.TRUE : Boolean.FALSE);
                if (info != null) broadcastDevice(info);
            } else if (BluetoothA2dp.ACTION_CONNECTION_STATE_CHANGED.equals(action)
                    || BluetoothHeadset.ACTION_CONNECTION_STATE_CHANGED.equals(action)) {
                int st = intent.getIntExtra(BluetoothProfile.EXTRA_STATE, -1);
                if (st == BluetoothProfile.STATE_CONNECTED) {
                    lastBondedRefreshMs = 0L;
                    BtDevInfo info = upsertDevice(dev, null, Boolean.TRUE);
                    if (info != null) {
                        if (!info.carplay && (hasConnectPermission() || HostPrivilege.isAvailable())) {
                            HostPrivilege.fetchBluetoothUuidsWithSdp(adapter, dev);
                        }
                        broadcastDevice(info);
                    }
                } else if (st == BluetoothProfile.STATE_DISCONNECTED) {
                    lastBondedRefreshMs = 0L;
                    boolean stillConn = checkDeviceConnected(dev);
                    BtDevInfo info = upsertDevice(dev, null, stillConn);
                    if (info != null) broadcastDevice(info);
                }
            } else if (BluetoothDevice.ACTION_UUID.equals(action)) {
                BtDevInfo info = upsertDevice(dev, null, null);
                Parcelable[] extraUuids = intent.getParcelableArrayExtra(BluetoothDevice.EXTRA_UUID);
                if (info != null && extraUuids != null) {
                    for (Parcelable p : extraUuids) {
                        if (p instanceof ParcelUuid) {
                            UUID u = ((ParcelUuid) p).getUuid();
                            if (isCarPlayUuid(u)) {
                                info.carplay = true;
                                rememberCarPlayPeer(info.mac);
                            }
                        }
                    }
                    broadcastDevice(info);
                }
            }
        }
    };

    HostBluetooth(Context context) {
        this.context = context.getApplicationContext();
        loadKnownCarPlayPeers();
        BluetoothManager bm = this.context.getSystemService(BluetoothManager.class);
        this.adapter = bm != null ? bm.getAdapter() : BluetoothAdapter.getDefaultAdapter();
        HostPrivilege.addListener((tier, resolvedBtMac) -> {
            if (tier != HostPrivilege.Tier.NONE) {
                onPermissionsGranted();
            }
            if (HostPrivilege.isValidHardwareMac(resolvedBtMac)) {
                String ev = "EVENT_LOCAL_ADDR " + resolvedBtMac;
                for (ClientWriter w : subscribers) w.send(ev);
            }
        });
    }

    private void markUserInitiatedPairing(String mac) {
        if (mac != null && !mac.isEmpty()) {
            userInitiatedPairMacs.put(mac.toUpperCase(Locale.US), SystemClock.elapsedRealtime());
        }
    }

    private boolean isRecentUserInitiatedPairing(String mac) {
        if (mac == null || mac.isEmpty()) return false;
        Long ts = userInitiatedPairMacs.get(mac.toUpperCase(Locale.US));
        if (ts == null) return false;
        if (SystemClock.elapsedRealtime() - ts <= USER_PAIRING_WINDOW_MS) {
            return true;
        }
        userInitiatedPairMacs.remove(mac.toUpperCase(Locale.US), ts);
        return false;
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
        if (HostPrivilege.isAvailable()) {
            HostPrivilege.grantRuntimePermissions(context);
        }
        loadKnownCarPlayPeers();
        registerReceiverIfNeeded();
        initProfileProxies();
        refreshBondedDevices(true);
        startRfcommServersIfNeeded();
        if (t != null) t.start();
    }

    private volatile long lastHostRefreshMs;

    /**
     * Asynchronously reconciles host Bluetooth adapter power and bonded/connected devices
     * (e.g. on foreground resume or privilege ready), debounced to avoid redundant work.
     */
    static void refreshFromHost() {
        HostBluetooth inst = instance;
        if (inst == null || !inst.running) return;
        long now = android.os.SystemClock.elapsedRealtime();
        if (now - inst.lastHostRefreshMs < 1000L) return;
        inst.lastHostRefreshMs = now;
        new Thread(() -> {
            if (!inst.running) return;
            try {
                if (HostPrivilege.isAvailable()) {
                    inst.virtualPowerOverride = null;
                }
                inst.refreshBondedDevices(true);
                inst.broadcastAdapterState();
            } catch (Throwable ignored) {
            }
        }, "bt-host-sync").start();
    }

    void onPermissionsGranted() {
        if (!running) return;
        initProfileProxies();
        refreshBondedDevices(true);
        startRfcommServersIfNeeded();
        broadcastAdapterState();
    }

    void shutdown() {
        synchronized (serverLock) {
            if (!running) return;
            running = false;
            sessionGen++;
            closeUnixServerLocked();
        }
        stopDiscoveryAndBle();
        stopRfcommServers();
        closeAllSessions();
        if (receiverRegistered) {
            receiverRegistered = false;
            try { context.unregisterReceiver(receiver); } catch (Throwable ignored) { }
        }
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
        f.addAction(BluetoothAdapter.ACTION_LOCAL_NAME_CHANGED);
        f.addAction(BluetoothDevice.ACTION_FOUND);
        f.addAction(BluetoothDevice.ACTION_NAME_CHANGED);
        f.addAction(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
        f.addAction(BluetoothDevice.ACTION_PAIRING_REQUEST);
        f.addAction(BluetoothDevice.ACTION_ACL_CONNECTED);
        f.addAction(BluetoothDevice.ACTION_ACL_DISCONNECTED);
        f.addAction(BluetoothA2dp.ACTION_CONNECTION_STATE_CHANGED);
        f.addAction(BluetoothHeadset.ACTION_CONNECTION_STATE_CHANGED);
        f.addAction(BluetoothDevice.ACTION_UUID);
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

    private void initProfileProxies() {
        if (adapter == null) return;
        BluetoothProfile.ServiceListener l = new BluetoothProfile.ServiceListener() {
            @Override
            public void onServiceConnected(int profile, BluetoothProfile proxy) {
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
            adapter.getProfileProxy(context, l, BluetoothProfile.A2DP);
            adapter.getProfileProxy(context, l, BluetoothProfile.HEADSET);
        } catch (Throwable ignored) {
        }
    }

    private boolean hasConnectPermission() {
        if (Build.VERSION.SDK_INT < 31) return true;
        return context.checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED;
    }

    private boolean hasScanPermission() {
        if (Build.VERSION.SDK_INT < 31) return true;
        return context.checkSelfPermission(Manifest.permission.BLUETOOTH_SCAN) == PackageManager.PERMISSION_GRANTED;
    }

    private boolean isEffectiveEnabled() {
        boolean hw = adapter != null && adapter.isEnabled();
        Boolean ov = virtualPowerOverride;
        return ov != null ? (ov && hw) : hw;
    }

    @SuppressLint("MissingPermission")
    private boolean checkDeviceConnected(BluetoothDevice dev) {
        try {
            Method m = BluetoothDevice.class.getMethod("isConnected");
            Object r = m.invoke(dev);
            if (r instanceof Boolean && (Boolean) r) return true;
        } catch (Throwable ignored) {
        }
        if (hasConnectPermission()) {
            try {
                BluetoothProfile a2dp = a2dpProxy;
                if (a2dp != null && a2dp.getConnectionState(dev) == BluetoothProfile.STATE_CONNECTED) return true;
                BluetoothProfile hfp = headsetProxy;
                if (hfp != null && hfp.getConnectionState(dev) == BluetoothProfile.STATE_CONNECTED) return true;
            } catch (Throwable ignored) {
            }
        }
        String mac = dev.getAddress().toUpperCase(Locale.US);
        BluetoothSocket inbound = inboundRfcommSockets.get(mac);
        if (inbound != null && inbound.isConnected()) return true;
        BluetoothSocket raw = activeRawSockets.get(mac);
        return raw != null && raw.isConnected();
    }

    @SuppressWarnings("unchecked")
    private void loadKnownCarPlayPeers() {
        try {
            Set<String> saved = context.getSharedPreferences(PREFS_CARPLAY, Context.MODE_PRIVATE)
                    .getStringSet(KEY_KNOWN_CARPLAY_MACS, null);
            if (saved != null) {
                for (String m : saved) {
                    if (m != null && !m.isEmpty()) {
                        knownCarPlayPeers.add(m.toUpperCase(Locale.US));
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        try {
            File cpPlist = new File(Kernel.home(context),
                    "root/private/var/mobile/Library/Preferences/com.apple.carplay.plist");
            if (cpPlist.isFile() && cpPlist.length() > 0 && cpPlist.length() < (1 << 20)) {
                byte[] raw = new byte[(int) cpPlist.length()];
                try (FileInputStream fis = new FileInputStream(cpPlist)) {
                    int off = 0;
                    while (off < raw.length) {
                        int r = fis.read(raw, off, raw.length - off);
                        if (r <= 0) break;
                        off += r;
                    }
                }
                if (BPlist.isBinaryPlist(raw)) {
                    Object parsed = BPlist.parse(raw);
                    if (parsed instanceof Map) {
                        Object pairings = ((Map<String, Object>) parsed).get("pairings");
                        if (pairings instanceof Map) {
                            for (Object entryVal : ((Map<?, ?>) pairings).values()) {
                                if (entryVal instanceof Map) {
                                    Object btAddr = ((Map<?, ?>) entryVal).get("bluetoothAddress");
                                    if (btAddr instanceof String && !((String) btAddr).isEmpty()) {
                                        rememberCarPlayPeer(((String) btAddr).trim());
                                    }
                                }
                            }
                        }
                    }
                }
            }
        } catch (Throwable ignored) {
        }
    }

    private void rememberCarPlayPeer(String mac) {
        if (mac == null || mac.isEmpty()) return;
        String norm = mac.toUpperCase(Locale.US);
        if (knownCarPlayPeers.add(norm)) {
            try {
                HashSet<String> copy = new HashSet<>(knownCarPlayPeers);
                context.getSharedPreferences(PREFS_CARPLAY, Context.MODE_PRIVATE)
                        .edit()
                        .putStringSet(KEY_KNOWN_CARPLAY_MACS, copy)
                        .apply();
            } catch (Throwable ignored) {
            }
        }
    }

    @SuppressLint("MissingPermission")
    private BtDevInfo upsertDevice(BluetoothDevice dev, Integer rssiOverride, Boolean connOverride) {
        if (dev == null || dev.getAddress() == null) return null;
        String mac = dev.getAddress().toUpperCase(Locale.US);
        BtDevInfo info = deviceTable.computeIfAbsent(mac, BtDevInfo::new);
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
                    if (dc == BluetoothClass.Device.AUDIO_VIDEO_CAR_AUDIO) info.carplay = true;
                }
            } catch (Throwable ignored) {
            }
            try {
                ParcelUuid[] uuids = dev.getUuids();
                if (uuids != null) {
                    for (ParcelUuid pu : uuids) {
                        if (pu != null && isCarPlayUuid(pu.getUuid())) {
                            info.carplay = true;
                            if (XCERTPLAY_UUID.equals(pu.getUuid())) {
                                inboundIap2Peers.add(mac);
                            }
                        }
                    }
                }
            } catch (Throwable ignored) {
            }
        }
        if (connOverride != null) {
            info.connected = connOverride;
        } else if (info.bonded || inboundRfcommSockets.containsKey(mac) || activeRawSockets.containsKey(mac)) {
            info.connected = checkDeviceConnected(dev);
        }
        if (inboundIap2Peers.contains(mac) || knownCarPlayPeers.contains(mac)) {
            info.carplay = true;
        }
        String lower = info.name.toLowerCase(Locale.US);
        if (lower.contains("carplay") || lower.contains("car ") || lower.contains("my car")
                || lower.contains("aion") || lower.contains("gac") || lower.contains("trumpchi")
                || lower.contains("geely") || lower.contains("zeekr") || lower.contains("lynk")
                || lower.contains("changan") || lower.contains("haval") || lower.contains("nio")
                || lower.contains("xpeng") || lower.contains("lixiang") || lower.contains("chery")
                || lower.contains("bmw") || lower.contains("audi") || lower.contains("mercedes")
                || lower.contains("vw") || lower.contains("byd") || lower.contains("xiaomi su7")
                || lower.contains("honda") || lower.contains("toyota") || lower.contains("ford")
                || lower.contains("frontlander") || lower.contains("wildlander") || lower.contains("highlander")
                || lower.contains("camry") || lower.contains("corolla") || lower.contains("rav4")
                || lower.contains("levin") || lower.contains("crown") || lower.contains("sienna")
                || lower.contains("avalon") || lower.contains("lexus")
                || lower.contains("hyundai") || lower.contains("kia") || lower.contains("mazda")
                || lower.contains("carlink") || lower.contains("autokit")) {
            info.carplay = true;
        }
        if (info.carplay) {
            rememberCarPlayPeer(mac);
        }
        if (info.name.isEmpty() && !info.bonded) {
            deviceTable.remove(mac);
            return null;
        }
        if (info.name.isEmpty()) {
            info.name = mac;
        }
        return info;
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
                if (c1 != null) for (BluetoothDevice d : c1) upsertDevice(d, null, Boolean.TRUE);
            }
            BluetoothProfile hfp = headsetProxy;
            if (hfp != null) {
                List<BluetoothDevice> c2 = hfp.getConnectedDevices();
                if (c2 != null) for (BluetoothDevice d : c2) upsertDevice(d, null, Boolean.TRUE);
            }
        } catch (Throwable ignored) {
        }
    }

    @SuppressLint("MissingPermission")
    private synchronized void startRfcommServersIfNeeded() {
        if (!running || adapter == null || !adapter.isEnabled() || !hasConnectPermission()) return;
        if (iap2ServerSocket == null) {
            BluetoothServerSocket srv = listenRfcommSdp("Wireless iAP", IAP2_UUID, true);
            if (srv != null) {
                iap2ServerSocket = srv;
                Thread t = new Thread(() -> acceptInboundRfcommLoop("Wireless iAP", IAP2_UUID, srv, true), "bt-sdp-iap2");
                t.setDaemon(true);
                t.start();
            }
        }
        if (iap2V2ServerSocket == null) {
            BluetoothServerSocket srv = listenRfcommSdp("Wireless iAP v2", IAP2_V2_SERVER_UUID, true);
            if (srv != null) {
                iap2V2ServerSocket = srv;
                Thread t = new Thread(() -> acceptInboundRfcommLoop("Wireless iAP v2", IAP2_V2_SERVER_UUID, srv, true), "bt-sdp-iap2-v2");
                t.setDaemon(true);
                t.start();
            }
        }
        if (carplayServerSocket == null) {
            BluetoothServerSocket srv = listenRfcommSdp("Wireless CarPlay", CARPLAY_UUID, true);
            if (srv != null) {
                carplayServerSocket = srv;
                Thread t = new Thread(() -> acceptInboundRfcommLoop("Wireless CarPlay", CARPLAY_UUID, srv, true), "bt-sdp-carplay");
                t.setDaemon(true);
                t.start();
            }
        }
    }

    @SuppressLint("MissingPermission")
    private BluetoothServerSocket listenRfcommSdp(String serviceName, UUID uuid, boolean preferInsecure) {
        try {
            return preferInsecure
                    ? adapter.listenUsingInsecureRfcommWithServiceRecord(serviceName, uuid)
                    : adapter.listenUsingRfcommWithServiceRecord(serviceName, uuid);
        } catch (Throwable firstErr) {
            try {
                return preferInsecure
                        ? adapter.listenUsingRfcommWithServiceRecord(serviceName, uuid)
                        : adapter.listenUsingInsecureRfcommWithServiceRecord(serviceName, uuid);
            } catch (Throwable secondErr) {
                Log.w(TAG, "rfcomm SDP register failed for " + serviceName + " (" + uuid + ")", secondErr);
                return null;
            }
        }
    }

    private synchronized void stopRfcommServers() {
        BluetoothServerSocket s1 = iap2ServerSocket;
        iap2ServerSocket = null;
        if (s1 != null) {
            try { s1.close(); } catch (IOException ignored) { }
        }
        BluetoothServerSocket s1v2 = iap2V2ServerSocket;
        iap2V2ServerSocket = null;
        if (s1v2 != null) {
            try { s1v2.close(); } catch (IOException ignored) { }
        }
        BluetoothServerSocket s2 = carplayServerSocket;
        carplayServerSocket = null;
        if (s2 != null) {
            try { s2.close(); } catch (IOException ignored) { }
        }
    }

    @SuppressLint("MissingPermission")
    private void acceptInboundRfcommLoop(String serviceName, UUID uuid, BluetoothServerSocket srv, boolean isIap2) {
        String uuidKey = uuid.toString().toLowerCase(Locale.US);
        try {
            while (running) {
                BluetoothSocket sock = srv.accept();
                if (sock == null) continue;
                BluetoothDevice dev = sock.getRemoteDevice();
                if (dev == null || dev.getAddress() == null) {
                    try { sock.close(); } catch (IOException ignored) { }
                    continue;
                }
                String mac = dev.getAddress().toUpperCase(Locale.US);
                long seq = isIap2 ? inboundSeqGen.getAndIncrement() : 0L;
                Log.i(TAG, "accepted inbound RFCOMM (" + serviceName + ", seq=" + seq + ") from " + mac);
                BluetoothSocket oldKeyed;
                BluetoothSocket oldDefault = null;
                BluetoothSocket prevActiveBt = null;
                LocalSocket prevActiveLocal = null;
                synchronized (inboundLock) {
                    if (seq > 0L) {
                        inboundSocketSeqs.put(sock, seq);
                    }
                    oldKeyed = inboundRfcommSockets.put(mac + "|" + uuidKey, sock);
                    if (isIap2) {
                        inboundIap2Peers.add(mac);
                        rememberCarPlayPeer(mac);
                        prevActiveBt = activeRawSockets.remove(mac);
                        prevActiveLocal = activeRawLocalSockets.remove(mac);
                        oldDefault = inboundRfcommSockets.put(mac, sock);
                        inboundLock.notifyAll();
                    }
                }
                if (oldKeyed != null && oldKeyed != sock) {
                    inboundSocketSeqs.remove(oldKeyed);
                    try { oldKeyed.close(); } catch (IOException ignored) { }
                }
                if (oldDefault != null && oldDefault != sock && oldDefault != oldKeyed) {
                    inboundSocketSeqs.remove(oldDefault);
                    try { oldDefault.close(); } catch (IOException ignored) { }
                }
                if (prevActiveBt != null && prevActiveBt != sock && prevActiveBt != oldKeyed && prevActiveBt != oldDefault) {
                    try { prevActiveBt.close(); } catch (IOException ignored) { }
                }
                closeQuietly(prevActiveLocal);
                BtDevInfo info = upsertDevice(dev, null, Boolean.TRUE);
                if (info != null) {
                    info.connected = true;
                    info.carplay = true;
                    rememberCarPlayPeer(mac);
                    if (isIap2) {
                        String inbEvt = "EVENT_IAP2_INBOUND " + mac + " " + seq;
                        for (ClientWriter w : subscribers) w.send(inbEvt);
                        broadcastDevice(info);
                    }
                }
            }
        } catch (IOException ignored) {
        } finally {
            synchronized (this) {
                if (iap2ServerSocket == srv) iap2ServerSocket = null;
                if (iap2V2ServerSocket == srv) iap2V2ServerSocket = null;
                if (carplayServerSocket == srv) carplayServerSocket = null;
            }
            try { srv.close(); } catch (IOException ignored) { }
        }
    }

    private ClaimedInboundSocket takeInboundRfcommSocket(String mac, UUID uuid) {
        synchronized (inboundLock) {
            String keyed = mac + "|" + uuid.toString().toLowerCase(Locale.US);
            BluetoothSocket sock = inboundRfcommSockets.remove(keyed);
            if (sock != null) {
                inboundRfcommSockets.remove(mac, sock);
                Long seqObj = inboundSocketSeqs.remove(sock);
                if (sock.isConnected()) {
                    return new ClaimedInboundSocket(sock, seqObj != null ? seqObj : 0L);
                }
                try { sock.close(); } catch (IOException ignored) { }
            }
            sock = inboundRfcommSockets.remove(mac);
            if (sock != null) {
                for (Map.Entry<String, BluetoothSocket> e : inboundRfcommSockets.entrySet()) {
                    if (e.getValue() == sock) inboundRfcommSockets.remove(e.getKey(), sock);
                }
                Long seqObj = inboundSocketSeqs.remove(sock);
                if (sock.isConnected()) {
                    return new ClaimedInboundSocket(sock, seqObj != null ? seqObj : 0L);
                }
                try { sock.close(); } catch (IOException ignored) { }
            }
            return null;
        }
    }

    private String formatDevFields(BtDevInfo d) {
        return d.mac + " " + (d.bonded ? 1 : 0) + " " + (d.connected ? 1 : 0) + " "
                + Integer.toHexString(d.btClass) + " " + (d.carplay ? 1 : 0) + " "
                + d.rssi + " " + sanitize(d.name);
    }

    private void broadcastAdapterState() {
        boolean enabled = isEffectiveEnabled();
        String name = getAdapterName();
        String msg = "EVENT_ADAPTER " + (enabled ? 1 : 0) + " " + name;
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
        boolean rawHandedOff = false;
        try {
            InputStream rawIn = client.getInputStream();
            while (running) {
                String line = readAsciiLine(rawIn);
                if (line == null) break;
                line = line.trim();
                if (line.isEmpty()) continue;
                if (line.startsWith("RFCOMM_RAW ")) {
                    String[] parts = line.split("\\s+");
                    if (parts.length >= 3) {
                        rawHandedOff = true;
                        handleRfcommRawStream(client, rawIn, writer, parts[1], parts[2]);
                        break;
                    }
                }
                dispatch(line, writer);
            }
        } catch (IOException ignored) {
        } finally {
            subscribers.remove(writer);
            if (lastBleClient == writer) lastBleClient = null;
            if (!rawHandedOff) {
                writer.close();
            }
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
                    + (hasConnectPermission() ? 1 : 0) + " " + (hasScanPermission() ? 1 : 0) + " " + getAdapterName());
            return;
        }
        if ("LOCAL_ADDR".equals(cmd)) {
            String mac = HostPrivilege.resolveBluetoothMac(context, adapter);
            if (!HostPrivilege.isValidHardwareMac(mac)) mac = "02:00:00:00:00:02";
            out.send("OK LOCAL_ADDR " + mac);
            return;
        }
        if ("SUBSCRIBE".equals(cmd)) {
            subscribers.add(out);
            refreshBondedDevices();
            out.send("OK SUBSCRIBE");
            String localMac = HostPrivilege.peekFastBluetoothMac(context);
            if (HostPrivilege.isValidHardwareMac(localMac)) {
                out.send("EVENT_LOCAL_ADDR " + localMac);
            }
            out.send("EVENT_ADAPTER " + (isEffectiveEnabled() ? 1 : 0) + " " + getAdapterName());
            for (BtDevInfo d : deviceTable.values()) {
                out.send("EVENT_DEV " + formatDevFields(d));
            }
            return;
        }
        if ("UNSUBSCRIBE".equals(cmd)) {
            subscribers.remove(out);
            out.send("OK UNSUBSCRIBE");
            return;
        }
        if ("SET_POWER".equals(cmd) && parts.length >= 2) {
            boolean wantOn = "1".equals(parts[1]);
            if (wantOn) {
                virtualPowerOverride = null;
                if (adapter != null && !adapter.isEnabled()) {
                    HostPrivilege.setBluetoothEnabled(context, adapter, true);
                }
            } else {
                boolean disabledDirectly = adapter != null && (!adapter.isEnabled()
                        || HostPrivilege.setBluetoothEnabled(context, adapter, false));
                if (!disabledDirectly) {
                    virtualPowerOverride = Boolean.FALSE;
                }
                stopDiscoveryAndBle();
            }
            broadcastAdapterState();
            out.send("OK SET_POWER");
            return;
        }
        if (adapter == null || !isEffectiveEnabled()) {
            if ("DEVICES".equals(cmd)) {
                out.send("OK DEVICES");
                return;
            }
            if ("SET_DISCOVERABLE".equals(cmd)) {
                out.send("OK SET_DISCOVERABLE");
                return;
            }
            out.send("ERR BT_OFF");
            return;
        }
        if ("SET_DISCOVERABLE".equals(cmd) && parts.length >= 2) {
            boolean wantDisc = "1".equals(parts[1]);
            int dur = parts.length >= 3 ? Math.max(0, parseInt(parts[2], 180)) : 180;
            int scanMode = wantDisc
                    ? BluetoothAdapter.SCAN_MODE_CONNECTABLE_DISCOVERABLE
                    : BluetoothAdapter.SCAN_MODE_CONNECTABLE;
            HostPrivilege.setBluetoothScanMode(adapter, scanMode, dur);
            out.send("OK SET_DISCOVERABLE");
        } else if ("DEVICES".equals(cmd)) {
            refreshBondedDevices();
            for (BtDevInfo d : deviceTable.values()) {
                out.send("DEV " + formatDevFields(d));
            }
            out.send("OK DEVICES");
        } else if ("SCAN_START".equals(cmd)) {
            refreshBondedDevices();
            if (hasScanPermission() || HostPrivilege.isAvailable()) {
                long now = SystemClock.elapsedRealtime();
                boolean hasActiveIap2 = !activeRawSockets.isEmpty() || !inboundRfcommSockets.isEmpty();
                if (!hasActiveIap2 && (lastClassicDiscoveryMs == 0L || (now - lastClassicDiscoveryMs) >= 30000L)) {
                    try {
                        if (!adapter.isDiscovering()) {
                            lastClassicDiscoveryMs = now;
                            HostPrivilege.startBluetoothDiscovery(adapter);
                        }
                    } catch (Throwable ignored) {
                    }
                }
                startBleScanInternal();
            }
            out.send("OK SCAN_START");
        } else if ("SCAN_STOP".equals(cmd)) {
            stopDiscoveryAndBle();
            out.send("OK SCAN_STOP");
        } else if ("CONNECT".equals(cmd) && parts.length >= 2) {
            if (!hasConnectPermission() && !HostPrivilege.isAvailable()) {
                out.send("ERR PERM_DENIED");
                return;
            }
            connectClassicDevice(parts[1].toUpperCase(Locale.US), out);
        } else if ("PAIR".equals(cmd) && parts.length >= 2) {
            if (!hasConnectPermission() && !HostPrivilege.isAvailable()) {
                out.send("ERR PERM_DENIED");
                return;
            }
            pairDevice(parts[1].toUpperCase(Locale.US), out);
        } else if ("UNPAIR".equals(cmd) && parts.length >= 2) {
            if (!hasConnectPermission() && !HostPrivilege.isAvailable()) {
                out.send("ERR PERM_DENIED");
                return;
            }
            unpairDevice(parts[1].toUpperCase(Locale.US), out);
        } else if ("DISCONNECT".equals(cmd) && parts.length >= 2) {
            String mac = parts[1].toUpperCase(Locale.US);
            lastBondedRefreshMs = 0L;
            try {
                BluetoothDevice dev = adapter.getRemoteDevice(mac);
                if (dev != null) tryDisconnectProfiles(dev);
            } catch (Throwable ignored) {
            }
            drainSocketsForMac(mac);
            BtDevInfo info = deviceTable.get(mac);
            if (info != null) {
                info.connected = false;
                broadcastDevice(info);
            }
            out.send("OK DISCONNECT " + mac);
        } else if ("BONDED".equals(cmd)) {
            if (!hasConnectPermission()) { out.send("ERR PERM_DENIED"); return; }
            Set<BluetoothDevice> bonded = adapter.getBondedDevices();
            if (bonded != null) {
                for (BluetoothDevice d : bonded) {
                    out.send("BONDED_DEV " + d.getAddress() + " " + d.getType() + " " + sanitize(d.getName()));
                }
            }
            out.send("OK BONDED");
        } else if ("RFCOMM_OPEN".equals(cmd) && parts.length >= 3) {
            if (!hasConnectPermission()) { out.send("ERR PERM_DENIED"); return; }
            openRfcomm(parts[1], parts[2], out);
        } else if ("RFCOMM_SEND".equals(cmd) && parts.length >= 3) {
            int h = parseInt(parts[1], -1);
            RfcommSession sess = rfcommSessions.get(h);
            if (sess == null) { out.send("ERR NO_HANDLE"); return; }
            byte[] data = fromHex(parts[2]);
            if (data == null) { out.send("ERR BAD_HEX"); return; }
            if (sess.write(data)) out.send("OK RFCOMM_SEND " + h);
            else out.send("ERR IO");
        } else if ("RFCOMM_CLOSE".equals(cmd) && parts.length >= 2) {
            int h = parseInt(parts[1], -1);
            RfcommSession sess = rfcommSessions.remove(h);
            if (sess != null) sess.close();
            out.send("OK RFCOMM_CLOSE " + h);
        } else if ("BLE_SCAN_START".equals(cmd)) {
            if (!hasScanPermission()) { out.send("ERR PERM_DENIED"); return; }
            lastBleClient = out;
            startBleScanInternal();
            out.send("OK BLE_SCAN_START");
        } else if ("BLE_SCAN_STOP".equals(cmd)) {
            stopBleScan();
            out.send("OK BLE_SCAN_STOP");
        } else if ("BLE_CONNECT".equals(cmd) && parts.length >= 2) {
            if (!hasConnectPermission()) { out.send("ERR PERM_DENIED"); return; }
            connectGatt(parts[1], out);
        } else if ("BLE_READ".equals(cmd) && parts.length >= 4) {
            if (!hasConnectPermission()) { out.send("ERR PERM_DENIED"); return; }
            GattSession g = gattSessions.get(parseInt(parts[1], -1));
            if (g == null) { out.send("ERR NO_HANDLE"); return; }
            out.send(g.read(parts[2], parts[3]) ? "OK BLE_READ" : "ERR BLE_OP");
        } else if ("BLE_WRITE".equals(cmd) && parts.length >= 5) {
            if (!hasConnectPermission()) { out.send("ERR PERM_DENIED"); return; }
            GattSession g = gattSessions.get(parseInt(parts[1], -1));
            byte[] data = fromHex(parts[4]);
            if (g == null || data == null) { out.send("ERR BAD_ARG"); return; }
            out.send(g.write(parts[2], parts[3], data) ? "OK BLE_WRITE" : "ERR BLE_OP");
        } else if ("BLE_NOTIFY".equals(cmd) && parts.length >= 5) {
            if (!hasConnectPermission()) { out.send("ERR PERM_DENIED"); return; }
            GattSession g = gattSessions.get(parseInt(parts[1], -1));
            if (g == null) { out.send("ERR NO_HANDLE"); return; }
            out.send(g.setNotify(parts[2], parts[3], "1".equals(parts[4])) ? "OK BLE_NOTIFY" : "ERR BLE_OP");
        } else if ("BLE_CLOSE".equals(cmd) && parts.length >= 2) {
            int h = parseInt(parts[1], -1);
            GattSession g = gattSessions.remove(h);
            if (g != null) g.close();
            out.send("OK BLE_CLOSE " + h);
        } else {
            out.send("ERR UNSUPPORTED");
        }
    }

    private void drainSocketsForMac(String mac) {
        if (mac == null || mac.isEmpty()) return;
        inboundIap2Peers.remove(mac);
        String prefix = mac + "|";
        BluetoothSocket raw;
        LocalSocket rawLocal;
        ArrayList<BluetoothSocket> toClose = new ArrayList<>();
        synchronized (inboundLock) {
            for (Map.Entry<String, BluetoothSocket> e : inboundRfcommSockets.entrySet()) {
                String k = e.getKey();
                if (mac.equals(k) || k.startsWith(prefix)) {
                    BluetoothSocket s = inboundRfcommSockets.remove(k);
                    if (s != null) {
                        inboundSocketSeqs.remove(s);
                        toClose.add(s);
                    }
                }
            }
            raw = activeRawSockets.remove(mac);
            rawLocal = activeRawLocalSockets.remove(mac);
        }
        for (BluetoothSocket s : toClose) {
            try { s.close(); } catch (IOException ignored) { }
        }
        if (raw != null) {
            try { raw.close(); } catch (IOException ignored) { }
        }
        closeQuietly(rawLocal);
    }

    private boolean tryConnectProfiles(BluetoothDevice dev) {
        boolean any = false;
        BluetoothProfile a2dp = a2dpProxy;
        if (a2dp != null && HostPrivilege.setBluetoothProfileConnection(a2dp, dev, true)) {
            any = true;
        }
        BluetoothProfile hfp = headsetProxy;
        if (hfp != null && HostPrivilege.setBluetoothProfileConnection(hfp, dev, true)) {
            any = true;
        }
        return any;
    }

    private void tryDisconnectProfiles(BluetoothDevice dev) {
        BluetoothProfile a2dp = a2dpProxy;
        if (a2dp != null) {
            HostPrivilege.setBluetoothProfileConnection(a2dp, dev, false);
        }
        BluetoothProfile hfp = headsetProxy;
        if (hfp != null) {
            HostPrivilege.setBluetoothProfileConnection(hfp, dev, false);
        }
    }

    @SuppressLint("MissingPermission")
    private void pairDevice(String mac, ClientWriter out) {
        try {
            lastBondedRefreshMs = 0L;
            BluetoothDevice dev = adapter.getRemoteDevice(mac);
            markUserInitiatedPairing(mac);
            boolean ok = dev.getBondState() == BluetoothDevice.BOND_BONDED
                    || HostPrivilege.createBluetoothBond(adapter, dev, BluetoothDevice.TRANSPORT_AUTO);
            BtDevInfo info = upsertDevice(dev, null, null);
            if (info != null) broadcastDevice(info);
            out.send(ok ? ("OK PAIR " + mac) : ("ERR PAIR " + mac));
        } catch (Throwable t) {
            out.send("ERR PAIR " + sanitize(t.getMessage()));
        }
    }

    @SuppressLint("MissingPermission")
    private void unpairDevice(String mac, ClientWriter out) {
        try {
            lastBondedRefreshMs = 0L;
            userInitiatedPairMacs.remove(mac);
            BluetoothDevice dev = adapter.getRemoteDevice(mac);
            if (dev != null) {
                tryDisconnectProfiles(dev);
            }
            drainSocketsForMac(mac);
            if (dev != null) {
                HostPrivilege.removeBluetoothBond(adapter, dev);
            }
            BtDevInfo info = deviceTable.get(mac);
            if (info != null) {
                info.connected = false;
                info.bonded = false;
                broadcastDevice(info);
            }
            out.send("OK UNPAIR " + mac);
        } catch (Throwable t) {
            out.send("ERR UNPAIR " + sanitize(t.getMessage()));
        }
    }

    @SuppressLint("MissingPermission")
    private void connectClassicDevice(String mac, ClientWriter out) {
        try {
            lastBondedRefreshMs = 0L;
            BluetoothDevice dev = adapter.getRemoteDevice(mac);
            BtDevInfo info = upsertDevice(dev, null, null);
            boolean hasActiveIap2 = activeRawSockets.containsKey(mac) || inboundRfcommSockets.containsKey(mac);
            if (dev.getBondState() == BluetoothDevice.BOND_NONE) {
                markUserInitiatedPairing(mac);
                HostPrivilege.createBluetoothBond(adapter, dev, BluetoothDevice.TRANSPORT_AUTO);
            } else if (!hasActiveIap2) {
                tryConnectProfiles(dev);
                if (info == null || !info.carplay) {
                    HostPrivilege.fetchBluetoothUuidsWithSdp(adapter, dev);
                }
            }
            if (info != null) {
                if (dev.getBondState() == BluetoothDevice.BOND_BONDED || hasActiveIap2) {
                    info.connected = true;
                }
                broadcastDevice(info);
            }
            out.send("OK CONNECT " + mac);
        } catch (Throwable t) {
            out.send("ERR CONNECT " + sanitize(t.getMessage()));
        }
    }

    @SuppressLint("MissingPermission")
    private void handleRfcommRawStream(LocalSocket localSock, InputStream localIn, ClientWriter out,
                                       String macRaw, String uuidStr) {
        String mac = macRaw.toUpperCase(Locale.US);
        if (adapter == null || !adapter.isEnabled() || (!hasConnectPermission() && !HostPrivilege.isAvailable())) {
            out.send("ERR RFCOMM_RAW BT_OFF");
            out.close();
            return;
        }
        BluetoothSocket btSock = null;
        long claimedSeq = 0L;
        try {
            if ((hasScanPermission() || HostPrivilege.isAvailable()) && adapter.isDiscovering()) {
                HostPrivilege.cancelBluetoothDiscovery(adapter);
            }
            BluetoothDevice dev = adapter.getRemoteDevice(mac);
            UUID primaryUuid;
            try {
                primaryUuid = UUID.fromString(uuidStr);
            } catch (IllegalArgumentException e) {
                primaryUuid = IAP2_ACCESSORY_UUID;
            }
            ClaimedInboundSocket claimed = takeInboundRfcommSocket(mac, primaryUuid);
            if (claimed == null && isCarPlayUuid(primaryUuid)) {
                long waitMs = (inboundIap2Peers.contains(mac) || knownCarPlayPeers.contains(mac)) ? 2500L : 1200L;
                long deadline = SystemClock.elapsedRealtime() + waitMs;
                synchronized (inboundLock) {
                    while (running && (claimed = takeInboundRfcommSocket(mac, primaryUuid)) == null) {
                        long rem = deadline - SystemClock.elapsedRealtime();
                        if (rem <= 0L) break;
                        try {
                            inboundLock.wait(rem);
                        } catch (InterruptedException ie) {
                            Thread.currentThread().interrupt();
                            break;
                        }
                    }
                }
            }
            if (claimed == null) {
                claimed = connectRfcommWithFallbackClaimed(dev, primaryUuid);
            }
            btSock = claimed.socket;
            claimedSeq = claimed.seq;

            BluetoothSocket prevBt;
            LocalSocket prevLocal;
            synchronized (inboundLock) {
                if (claimedSeq == 0L) {
                    ClaimedInboundSocket lateInbound = takeInboundRfcommSocket(mac, primaryUuid);
                    if (lateInbound != null) {
                        try { btSock.close(); } catch (IOException ignored) { }
                        btSock = lateInbound.socket;
                        claimedSeq = lateInbound.seq;
                    }
                }
                prevBt = activeRawSockets.put(mac, btSock);
                prevLocal = activeRawLocalSockets.put(mac, localSock);
            }
            if (prevBt != null && prevBt != btSock) {
                try { prevBt.close(); } catch (IOException ignored) { }
            }
            if (prevLocal != null && prevLocal != localSock) {
                closeQuietly(prevLocal);
            }
            BtDevInfo info = upsertDevice(dev, null, Boolean.TRUE);
            if (info != null) broadcastDevice(info);

            Log.i(TAG, "RFCOMM_RAW bound for " + mac + " (inboundSeq=" + claimedSeq + ")");
            out.send("OK RFCOMM_RAW " + claimedSeq);

            final BluetoothSocket activeBt = btSock;
            final long sessionSeq = claimedSeq;
            OutputStream localOut = localSock.getOutputStream();
            InputStream btIn = activeBt.getInputStream();
            OutputStream btOut = activeBt.getOutputStream();

            Thread tx = new Thread(() -> {
                byte[] buf = new byte[4096];
                int txCount = 0;
                try {
                    int n;
                    while ((n = localIn.read(buf)) > 0) {
                        txCount++;
                        if (txCount <= 3) {
                            Log.i(TAG, "iAP2 RFCOMM TX #" + txCount + " -> " + mac
                                    + " (" + n + "B, seq=" + sessionSeq + ")");
                        }
                        btOut.write(buf, 0, n);
                        btOut.flush();
                    }
                } catch (IOException ignored) {
                } finally {
                    try { activeBt.close(); } catch (IOException ignored) { }
                }
            }, "bt-raw-tx-" + mac);
            tx.start();

            byte[] rxBuf = new byte[4096];
            byte[] iap2Win = new byte[1024];
            int iap2WinLen = 0;
            boolean wifiInfoSeen = false;
            int rxCount = 0;
            int n;
            while ((n = btIn.read(rxBuf)) > 0) {
                rxCount++;
                if (rxCount <= 3) {
                    Log.i(TAG, "iAP2 RFCOMM RX #" + rxCount + " <- " + mac
                            + " (" + n + "B, seq=" + sessionSeq + ")");
                }
                if (!wifiInfoSeen) {
                    int copyLen = Math.min(n, iap2Win.length);
                    if (iap2WinLen + copyLen > iap2Win.length) {
                        int keep = Math.min(iap2WinLen, 256);
                        System.arraycopy(iap2Win, iap2WinLen - keep, iap2Win, 0, keep);
                        iap2WinLen = keep;
                        copyLen = Math.min(n, iap2Win.length - iap2WinLen);
                    }
                    System.arraycopy(rxBuf, 0, iap2Win, iap2WinLen, copyLen);
                    iap2WinLen += copyLen;
                    if (tryExtractIap2WifiInfo(mac, iap2Win, iap2WinLen)) {
                        wifiInfoSeen = true;
                    }
                }
                localOut.write(rxBuf, 0, n);
                localOut.flush();
            }
        } catch (Throwable t) {
            out.send("ERR RFCOMM_RAW " + sanitize(t.getMessage()));
        } finally {
            if (btSock != null) {
                activeRawSockets.remove(mac, btSock);
                try { btSock.close(); } catch (IOException ignored) { }
            }
            activeRawLocalSockets.remove(mac, localSock);
            if (claimedSeq > 0L || btSock != null) {
                Log.i(TAG, "RFCOMM_RAW closed for " + mac + " (inboundSeq=" + claimedSeq + ")");
            }
            out.close();
        }
    }

    /**
     * Scans inbound iAP2 control bytes for Message 0x5703 (WiFiInformation: 0x40 0x40 <msgLen:u16> 0x57 0x03)
     * and triggers WifiLink.connectCarPlaySoftAp immediately so 5 GHz SoftAP association begins on primary
     * wlan0 without waiting on guest wifid scan delays.
     */
    private boolean tryExtractIap2WifiInfo(String mac, byte[] buf, int len) {
        for (int i = 0; i + 6 <= len; i++) {
            if ((buf[i] & 0xff) != 0x40 || (buf[i + 1] & 0xff) != 0x40) continue;
            if ((buf[i + 4] & 0xff) != 0x57 || (buf[i + 5] & 0xff) != 0x03) continue;
            int msgLen = ((buf[i + 2] & 0xff) << 8) | (buf[i + 3] & 0xff);
            if (msgLen < 10 || msgLen > 512) continue;
            if (i + msgLen > len) return false;

            String ssid = null;
            String psk = "";
            int secType = 2;
            int channel = 0;
            int p = i + 6;
            int end = i + msgLen;
            while (p + 4 <= end) {
                int pLen = ((buf[p] & 0xff) << 8) | (buf[p + 1] & 0xff);
                int pId = ((buf[p + 2] & 0xff) << 8) | (buf[p + 3] & 0xff);
                if (pLen < 4 || p + pLen > end) break;
                int vOff = p + 4;
                int vLen = pLen - 4;
                if (pId == 0x0001 && vLen > 0) {
                    int sLen = vLen;
                    while (sLen > 0 && buf[vOff + sLen - 1] == 0) sLen--;
                    if (sLen > 0) ssid = new String(buf, vOff, sLen, StandardCharsets.UTF_8);
                } else if (pId == 0x0002 && vLen > 0) {
                    int kLen = vLen;
                    while (kLen > 0 && buf[vOff + kLen - 1] == 0) kLen--;
                    if (kLen > 0) psk = new String(buf, vOff, kLen, StandardCharsets.UTF_8);
                } else if (pId == 0x0003 && vLen >= 1) {
                    secType = buf[vOff] & 0xff;
                } else if (pId == 0x0004 && vLen >= 1) {
                    channel = (vLen >= 2)
                            ? (((buf[vOff] & 0xff) << 8) | (buf[vOff + 1] & 0xff))
                            : (buf[vOff] & 0xff);
                }
                p += pLen;
            }
            if (ssid != null && !ssid.isEmpty()) {
                rememberCarPlayPeer(mac);
                Log.i(TAG, "iAP2 0x5703 WiFiInformation from " + mac + ": ssid=" + ssid
                        + " ch=" + channel + " sec=" + secType);
                WifiLink.connectCarPlaySoftAp(context, ssid, null, psk, secType == 3);
                return true;
            }
        }
        return false;
    }

    @SuppressLint("MissingPermission")
    private ClaimedInboundSocket connectRfcommWithFallbackClaimed(BluetoothDevice dev, UUID uuid) throws IOException {
        String mac = dev.getAddress() != null ? dev.getAddress().toUpperCase(Locale.US) : "";
        if (!mac.isEmpty()) {
            ClaimedInboundSocket inbound = takeInboundRfcommSocket(mac, uuid);
            if (inbound != null) return inbound;
        }
        LinkedHashSet<UUID> candidateSet = new LinkedHashSet<>();
        if (uuid != null && (!isCarPlayUuid(uuid) || !SPP_UUID.equals(uuid))) {
            candidateSet.add(uuid);
        }
        if (isCarPlayUuid(uuid)) {
            candidateSet.add(IAP2_ACCESSORY_UUID);
            candidateSet.add(IAP2_V2_ACCESSORY_UUID);
            candidateSet.add(CARPLAY_UUID);
            candidateSet.add(XCERTPLAY_UUID);
        } else {
            candidateSet.add(IAP2_ACCESSORY_UUID);
            candidateSet.add(SPP_UUID);
        }
        UUID[] tries = candidateSet.toArray(new UUID[0]);
        IOException lastErr = null;
        for (UUID u : tries) {
            if (!mac.isEmpty()) {
                ClaimedInboundSocket inbound = takeInboundRfcommSocket(mac, u);
                if (inbound != null) return inbound;
            }
            BluetoothSocket s = null;
            try {
                s = dev.createInsecureRfcommSocketToServiceRecord(u);
                s.connect();
                return new ClaimedInboundSocket(s, 0L);
            } catch (IOException e1) {
                lastErr = e1;
                if (s != null) try { s.close(); } catch (IOException ignored) { }
                if (!mac.isEmpty()) {
                    ClaimedInboundSocket inbound = takeInboundRfcommSocket(mac, u);
                    if (inbound != null) return inbound;
                }
                if (!inboundIap2Peers.contains(mac)) {
                    try {
                        s = dev.createRfcommSocketToServiceRecord(u);
                        s.connect();
                        return new ClaimedInboundSocket(s, 0L);
                    } catch (IOException e2) {
                        lastErr = e2;
                        if (s != null) try { s.close(); } catch (IOException ignored) { }
                    }
                }
            }
        }
        if (!mac.isEmpty()) {
            ClaimedInboundSocket inbound = takeInboundRfcommSocket(mac, uuid);
            if (inbound != null) return inbound;
        }
        throw lastErr != null ? lastErr : new IOException("rfcomm_connect_failed");
    }

    @SuppressLint("MissingPermission")
    private BluetoothSocket connectRfcommWithFallback(BluetoothDevice dev, UUID uuid) throws IOException {
        return connectRfcommWithFallbackClaimed(dev, uuid).socket;
    }

    @SuppressLint("MissingPermission")
    private void openRfcomm(String mac, String uuidStr, ClientWriter out) {
        int handle = nextHandle.getAndIncrement();
        new Thread(() -> {
            BluetoothSocket sock = null;
            try {
                BluetoothDevice dev = adapter.getRemoteDevice(mac);
                UUID uuid = UUID.fromString(uuidStr);
                sock = connectRfcommWithFallback(dev, uuid);
                RfcommSession sess = new RfcommSession(handle, sock, out);
                rfcommSessions.put(handle, sess);
                out.send("OK RFCOMM_OPEN " + handle);
                sess.readLoop();
            } catch (Exception e) {
                if (sock != null) try { sock.close(); } catch (IOException ignored) { }
                out.send("ERR RFCOMM_OPEN " + sanitize(e.getMessage()));
            } finally {
                rfcommSessions.remove(handle);
            }
        }, "bt-rfcomm-" + handle).start();
    }

    @SuppressLint("MissingPermission")
    private void startBleScanInternal() {
        if (activeScan != null || adapter == null || !adapter.isEnabled() || !hasScanPermission()) return;
        BluetoothLeScanner scanner = adapter.getBluetoothLeScanner();
        if (scanner == null) return;
        ScanCallback cb = new ScanCallback() {
            @Override
            public void onScanResult(int callbackType, ScanResult result) {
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
                    if (info.type == BluetoothDevice.DEVICE_TYPE_CLASSIC) {
                        info.type = BluetoothDevice.DEVICE_TYPE_LE;
                    }
                    long now = SystemClock.elapsedRealtime();
                    if (!existed || nameChanged || (now - info.lastBroadcastMs) >= 5000L) {
                        broadcastDevice(info);
                    }
                }
                ClientWriter w = lastBleClient;
                if (w != null) {
                    w.send("BLE_FOUND " + dev.getAddress() + " " + result.getRssi() + " " + name);
                }
            }
        };
        activeScan = cb;
        try {
            scanner.startScan(cb);
        } catch (Throwable ignored) {
            activeScan = null;
        }
    }

    @SuppressLint("MissingPermission")
    private void stopDiscoveryAndBle() {
        if (adapter != null && adapter.isEnabled() && (hasScanPermission() || HostPrivilege.isAvailable())) {
            try {
                if (adapter.isDiscovering()) HostPrivilege.cancelBluetoothDiscovery(adapter);
            } catch (Throwable ignored) {
            }
        }
        stopBleScan();
    }

    @SuppressLint("MissingPermission")
    private void stopBleScan() {
        ScanCallback cb = activeScan;
        activeScan = null;
        if (cb != null && adapter != null && adapter.isEnabled() && hasScanPermission()) {
            BluetoothLeScanner scanner = adapter.getBluetoothLeScanner();
            if (scanner != null) {
                try { scanner.stopScan(cb); } catch (RuntimeException ignored) { }
            }
        }
    }

    @SuppressLint("MissingPermission")
    private void connectGatt(String mac, ClientWriter out) {
        try {
            BluetoothDevice dev = adapter.getRemoteDevice(mac);
            int handle = nextHandle.getAndIncrement();
            GattSession sess = new GattSession(handle, out);
            BluetoothGatt gatt = dev.connectGatt(context, false, sess.callback, BluetoothDevice.TRANSPORT_LE);
            if (gatt == null) { out.send("ERR BLE_CONNECT"); return; }
            sess.gatt = gatt;
            gattSessions.put(handle, sess);
            out.send("OK BLE_CONNECT " + handle);
        } catch (IllegalArgumentException e) {
            out.send("ERR BAD_MAC");
        }
    }

    private void closeAllSessions() {
        for (Map.Entry<Integer, RfcommSession> e : rfcommSessions.entrySet()) e.getValue().close();
        rfcommSessions.clear();
        for (Map.Entry<String, BluetoothSocket> e : inboundRfcommSockets.entrySet()) {
            try { e.getValue().close(); } catch (IOException ignored) { }
        }
        inboundRfcommSockets.clear();
        inboundSocketSeqs.clear();
        for (Map.Entry<String, BluetoothSocket> e : activeRawSockets.entrySet()) {
            try { e.getValue().close(); } catch (IOException ignored) { }
        }
        activeRawSockets.clear();
        for (Map.Entry<String, LocalSocket> e : activeRawLocalSockets.entrySet()) {
            closeQuietly(e.getValue());
        }
        activeRawLocalSockets.clear();
        for (Map.Entry<Integer, GattSession> e : gattSessions.entrySet()) e.getValue().close();
        gattSessions.clear();
    }

    private static final class ClientWriter {
        private final LocalSocket socket;
        private final Object lock = new Object();
        private volatile boolean closed;

        ClientWriter(LocalSocket socket) {
            this.socket = socket;
        }

        void send(String line) {
            if (closed) return;
            if (Looper.myLooper() == Looper.getMainLooper()) {
                ASYNC_TX.execute(() -> writeSync(line));
            } else {
                writeSync(line);
            }
        }

        private void writeSync(String line) {
            synchronized (lock) {
                if (closed) return;
                try {
                    OutputStream os = socket.getOutputStream();
                    os.write((line + "\n").getBytes(StandardCharsets.UTF_8));
                    os.flush();
                } catch (IOException e) {
                    closed = true;
                }
            }
        }

        void close() {
            closed = true;
            closeQuietly(socket);
        }
    }

    private static final class RfcommSession {
        private final int handle;
        private final BluetoothSocket socket;
        private final ClientWriter out;

        RfcommSession(int handle, BluetoothSocket socket, ClientWriter out) {
            this.handle = handle;
            this.socket = socket;
            this.out = out;
        }

        boolean write(byte[] data) {
            try {
                OutputStream os = socket.getOutputStream();
                os.write(data);
                os.flush();
                return true;
            } catch (IOException e) {
                return false;
            }
        }

        void readLoop() {
            byte[] buf = new byte[1024];
            try {
                InputStream is = socket.getInputStream();
                int n;
                while ((n = is.read(buf)) > 0) {
                    out.send("RFCOMM_DATA " + handle + " " + toHex(buf, n));
                }
            } catch (IOException ignored) {
            } finally {
                close();
                out.send("RFCOMM_CLOSED " + handle);
            }
        }

        void close() {
            try { socket.close(); } catch (IOException ignored) { }
        }
    }

    @SuppressLint("MissingPermission")
    @SuppressWarnings("deprecation")
    private final class GattSession {
        private final int handle;
        private final ClientWriter out;
        volatile BluetoothGatt gatt;

        GattSession(int handle, ClientWriter out) {
            this.handle = handle;
            this.out = out;
        }

        final BluetoothGattCallback callback = new BluetoothGattCallback() {
            @Override
            public void onConnectionStateChange(BluetoothGatt g, int status, int newState) {
                if (newState == BluetoothProfile.STATE_CONNECTED) {
                    out.send("BLE_CONNECTED " + handle);
                    g.discoverServices();
                } else if (newState == BluetoothProfile.STATE_DISCONNECTED) {
                    gattSessions.remove(handle);
                    out.send("BLE_DISCONNECTED " + handle + " " + status);
                    close();
                }
            }

            @Override
            public void onServicesDiscovered(BluetoothGatt g, int status) {
                if (status != BluetoothGatt.GATT_SUCCESS) {
                    out.send("BLE_SERVICES_ERR " + handle + " " + status);
                    return;
                }
                for (BluetoothGattService svc : g.getServices()) {
                    for (BluetoothGattCharacteristic ch : svc.getCharacteristics()) {
                        out.send("BLE_CHAR " + handle + " " + svc.getUuid() + " " + ch.getUuid() + " " + ch.getProperties());
                    }
                }
                out.send("BLE_SERVICES_DONE " + handle);
            }

            @Override
            public void onCharacteristicRead(BluetoothGatt g, BluetoothGattCharacteristic ch, int status) {
                byte[] v = ch.getValue();
                out.send("BLE_READ_VAL " + handle + " " + ch.getUuid() + " " + status + " " + (v != null ? toHex(v, v.length) : ""));
            }

            @Override
            public void onCharacteristicChanged(BluetoothGatt g, BluetoothGattCharacteristic ch) {
                byte[] v = ch.getValue();
                out.send("BLE_NOTIFY_DATA " + handle + " " + ch.getUuid() + " " + (v != null ? toHex(v, v.length) : ""));
            }
        };

        private BluetoothGattCharacteristic findChar(String svcUuid, String chrUuid) {
            BluetoothGatt g = gatt;
            if (g == null) return null;
            try {
                BluetoothGattService svc = g.getService(UUID.fromString(svcUuid));
                return svc != null ? svc.getCharacteristic(UUID.fromString(chrUuid)) : null;
            } catch (IllegalArgumentException e) {
                return null;
            }
        }

        boolean read(String svcUuid, String chrUuid) {
            BluetoothGatt g = gatt;
            BluetoothGattCharacteristic ch = findChar(svcUuid, chrUuid);
            return g != null && ch != null && g.readCharacteristic(ch);
        }

        boolean write(String svcUuid, String chrUuid, byte[] data) {
            BluetoothGatt g = gatt;
            BluetoothGattCharacteristic ch = findChar(svcUuid, chrUuid);
            if (g == null || ch == null) return false;
            ch.setValue(data);
            return g.writeCharacteristic(ch);
        }

        boolean setNotify(String svcUuid, String chrUuid, boolean enable) {
            BluetoothGatt g = gatt;
            BluetoothGattCharacteristic ch = findChar(svcUuid, chrUuid);
            if (g == null || ch == null) return false;
            if (!g.setCharacteristicNotification(ch, enable)) return false;
            BluetoothGattDescriptor desc = ch.getDescriptor(CCCD_UUID);
            if (desc != null) {
                desc.setValue(enable ? BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
                        : BluetoothGattDescriptor.DISABLE_NOTIFICATION_VALUE);
                g.writeDescriptor(desc);
            }
            return true;
        }

        void close() {
            BluetoothGatt g = gatt;
            gatt = null;
            if (g != null) {
                try { g.close(); } catch (RuntimeException ignored) { }
            }
        }
    }

    private static String sanitize(String s) {
        if (s == null) return "";
        return s.replace('\r', ' ').replace('\n', ' ').trim();
    }

    private static int parseInt(String s, int def) {
        try { return Integer.parseInt(s); } catch (NumberFormatException e) { return def; }
    }

    private static String toHex(byte[] b, int len) {
        char[] hex = "0123456789abcdef".toCharArray();
        char[] out = new char[len * 2];
        for (int i = 0; i < len; ++i) {
            int v = b[i] & 0xFF;
            out[i * 2] = hex[v >>> 4];
            out[i * 2 + 1] = hex[v & 0x0F];
        }
        return new String(out);
    }

    private static byte[] fromHex(String s) {
        if (s == null || (s.length() & 1) != 0) return null;
        int n = s.length() / 2;
        byte[] out = new byte[n];
        for (int i = 0; i < n; ++i) {
            int hi = Character.digit(s.charAt(i * 2), 16);
            int lo = Character.digit(s.charAt(i * 2 + 1), 16);
            if (hi < 0 || lo < 0) return null;
            out[i] = (byte) ((hi << 4) | lo);
        }
        return out;
    }
}
