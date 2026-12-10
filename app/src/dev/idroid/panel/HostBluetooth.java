// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.annotation.SuppressLint;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothClass;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattDescriptor;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.BluetoothSocket;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanResult;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.ParcelUuid;
import android.os.Parcelable;
import android.util.Log;

import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.lang.reflect.Method;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArraySet;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Non-root Android Bluetooth compatibility bridge on 127.0.0.1:27044.
 * Exposes standard Android SDK capabilities (bonded & discovered Classic + BLE devices,
 * pairing/ACL events, Classic Bluetooth iAP2/SPP RFCOMM raw streams for CarPlay PTY com-ports,
 * BLE scanning, and BLE GATT read/write/notify) to guest daemon idroid-bt.
 */
final class HostBluetooth {
    private static final String TAG = "iDroid";
    static final int PORT = 27044;
    private static final UUID CCCD_UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb");
    private static final UUID IAP2_UUID = UUID.fromString("00000000-deca-fade-deca-deafdecacafe");
    private static final UUID CARPLAY_UUID = UUID.fromString("2d8d2466-e14d-451c-88bc-7301abea291a");
    private static final UUID SPP_UUID = UUID.fromString("00001101-0000-1000-8000-00805f9b34fb");

    private static HostBluetooth instance;

    static synchronized HostBluetooth getInstance(Context context) {
        if (instance == null) {
            instance = new HostBluetooth(context.getApplicationContext());
        }
        return instance;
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

        BtDevInfo(String mac) {
            this.mac = mac;
        }
    }

    private final Context context;
    private final BluetoothAdapter adapter;
    private final AtomicInteger nextHandle = new AtomicInteger(1);
    private final ConcurrentHashMap<String, BtDevInfo> deviceTable = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<Integer, RfcommSession> rfcommSessions = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<String, BluetoothSocket> activeRawSockets = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<Integer, GattSession> gattSessions = new ConcurrentHashMap<>();
    private final CopyOnWriteArraySet<ClientWriter> subscribers = new CopyOnWriteArraySet<>();

    private volatile boolean running;
    private volatile boolean receiverRegistered;
    private volatile Boolean virtualPowerOverride;
    private volatile BluetoothProfile a2dpProxy;
    private volatile BluetoothProfile headsetProxy;
    private ServerSocket server;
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
                    refreshBondedDevices();
                }
                broadcastAdapterState();
                return;
            }
            BluetoothDevice dev = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE);
            if (dev == null) return;
            if (BluetoothDevice.ACTION_FOUND.equals(action)) {
                int rssi = intent.getShortExtra(BluetoothDevice.EXTRA_RSSI, (short) -65);
                BtDevInfo info = upsertDevice(dev, rssi, null);
                if (info != null) broadcastDevice(info);
            } else if (BluetoothDevice.ACTION_BOND_STATE_CHANGED.equals(action)) {
                BtDevInfo info = upsertDevice(dev, null, null);
                if (info != null) broadcastDevice(info);
            } else if (BluetoothDevice.ACTION_ACL_CONNECTED.equals(action)) {
                BtDevInfo info = upsertDevice(dev, null, Boolean.TRUE);
                if (info != null) broadcastDevice(info);
            } else if (BluetoothDevice.ACTION_ACL_DISCONNECTED.equals(action)) {
                BtDevInfo info = upsertDevice(dev, null, Boolean.FALSE);
                if (info != null) broadcastDevice(info);
            } else if (BluetoothDevice.ACTION_UUID.equals(action)) {
                BtDevInfo info = upsertDevice(dev, null, null);
                Parcelable[] extraUuids = intent.getParcelableArrayExtra(BluetoothDevice.EXTRA_UUID);
                if (info != null && extraUuids != null) {
                    for (Parcelable p : extraUuids) {
                        if (p instanceof ParcelUuid) {
                            UUID u = ((ParcelUuid) p).getUuid();
                            if (IAP2_UUID.equals(u) || CARPLAY_UUID.equals(u)) {
                                info.carplay = true;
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
        BluetoothManager bm = (BluetoothManager) this.context.getSystemService(Context.BLUETOOTH_SERVICE);
        this.adapter = bm != null ? bm.getAdapter() : BluetoothAdapter.getDefaultAdapter();
    }

    void start() {
        if (running) return;
        running = true;
        registerReceiverIfNeeded();
        initProfileProxies();
        refreshBondedDevices();
        acceptThread = new Thread(this::acceptLoop, "bt-bridge");
        acceptThread.start();
    }

    void stop() {
        running = false;
        stopDiscoveryAndBle();
        closeAllSessions();
        if (receiverRegistered) {
            receiverRegistered = false;
            try { context.unregisterReceiver(receiver); } catch (Throwable ignored) { }
        }
        ServerSocket s = server;
        server = null;
        if (s != null) {
            try { s.close(); } catch (IOException ignored) { }
        }
        if (acceptThread != null) acceptThread.interrupt();
    }

    private void registerReceiverIfNeeded() {
        if (receiverRegistered) return;
        IntentFilter f = new IntentFilter();
        f.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
        f.addAction(BluetoothDevice.ACTION_FOUND);
        f.addAction(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
        f.addAction(BluetoothDevice.ACTION_ACL_CONNECTED);
        f.addAction(BluetoothDevice.ACTION_ACL_DISCONNECTED);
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
                refreshBondedDevices();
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
        BluetoothSocket raw = activeRawSockets.get(dev.getAddress().toUpperCase(Locale.US));
        return raw != null && raw.isConnected();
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
                        if (pu != null && (IAP2_UUID.equals(pu.getUuid()) || CARPLAY_UUID.equals(pu.getUuid()))) {
                            info.carplay = true;
                        }
                    }
                }
            } catch (Throwable ignored) {
            }
        }
        if (connOverride != null) {
            info.connected = connOverride;
        } else if (info.bonded) {
            info.connected = checkDeviceConnected(dev);
        }
        String lower = info.name.toLowerCase(Locale.US);
        if (lower.contains("carplay") || lower.contains("car ") || lower.contains("my car")
                || lower.contains("bmw") || lower.contains("audi") || lower.contains("mercedes")
                || lower.contains("vw") || lower.contains("byd") || lower.contains("xiaomi su7")
                || lower.contains("carlink") || lower.contains("autokit")) {
            info.carplay = true;
        }
        // Filter pure unnamed BLE beacons so iOS Settings -> Bluetooth only shows named/bonded devices
        if (info.name.isEmpty() && !info.bonded) {
            deviceTable.remove(mac);
            return null;
        }
        if (info.name.isEmpty()) {
            info.name = mac;
        }
        return info;
    }

    @SuppressLint("MissingPermission")
    private void refreshBondedDevices() {
        if (adapter == null || !adapter.isEnabled() || !hasConnectPermission()) return;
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

    private void acceptLoop() {
        try (ServerSocket ss = new ServerSocket(PORT, 16, InetAddress.getByName("127.0.0.1"))) {
            ss.setReuseAddress(true);
            server = ss;
            while (running) {
                Socket client = ss.accept();
                client.setTcpNoDelay(true);
                new Thread(() -> handleClient(client), "bt-client").start();
            }
        } catch (IOException e) {
            if (running) Log.w(TAG, "bt bridge listener stopped", e);
        }
    }

    private void handleClient(Socket client) {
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
        if ("SUBSCRIBE".equals(cmd)) {
            subscribers.add(out);
            refreshBondedDevices();
            out.send("OK SUBSCRIBE");
            out.send("EVENT_ADAPTER " + (isEffectiveEnabled() ? 1 : 0) + " " + getAdapterName());
            for (BtDevInfo d : deviceTable.values()) {
                out.send("EVENT_DEV " + formatDevFields(d));
            }
            return;
        }
        if ("SET_POWER".equals(cmd) && parts.length >= 2) {
            boolean wantOn = "1".equals(parts[1]);
            if (wantOn) {
                virtualPowerOverride = null;
                if (adapter != null && !adapter.isEnabled() && hasConnectPermission()) {
                    try {
                        Intent req = new Intent(BluetoothAdapter.ACTION_REQUEST_ENABLE);
                        req.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                        context.startActivity(req);
                    } catch (Throwable ignored) {
                    }
                }
            } else {
                virtualPowerOverride = Boolean.FALSE;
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
            out.send("ERR BT_OFF");
            return;
        }
        if ("DEVICES".equals(cmd)) {
            refreshBondedDevices();
            for (BtDevInfo d : deviceTable.values()) {
                out.send("DEV " + formatDevFields(d));
            }
            out.send("OK DEVICES");
        } else if ("SCAN_START".equals(cmd)) {
            refreshBondedDevices();
            if (hasScanPermission()) {
                try {
                    if (adapter.isDiscovering()) adapter.cancelDiscovery();
                    adapter.startDiscovery();
                } catch (Throwable ignored) {
                }
                startBleScanInternal();
            }
            out.send("OK SCAN_START");
        } else if ("SCAN_STOP".equals(cmd)) {
            stopDiscoveryAndBle();
            out.send("OK SCAN_STOP");
        } else if ("CONNECT".equals(cmd) && parts.length >= 2) {
            if (!hasConnectPermission()) { out.send("ERR PERM_DENIED"); return; }
            connectClassicDevice(parts[1].toUpperCase(Locale.US), out);
        } else if ("DISCONNECT".equals(cmd) && parts.length >= 2) {
            String mac = parts[1].toUpperCase(Locale.US);
            BluetoothSocket raw = activeRawSockets.remove(mac);
            if (raw != null) {
                try { raw.close(); } catch (IOException ignored) { }
            }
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

    @SuppressLint("MissingPermission")
    private void connectClassicDevice(String mac, ClientWriter out) {
        try {
            BluetoothDevice dev = adapter.getRemoteDevice(mac);
            BtDevInfo info = upsertDevice(dev, null, null);
            if (dev.getBondState() == BluetoothDevice.BOND_NONE) {
                dev.createBond();
            } else {
                try { dev.fetchUuidsWithSdp(); } catch (Throwable ignored) { }
            }
            if (info != null) {
                if (dev.getBondState() == BluetoothDevice.BOND_BONDED) {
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
    private void handleRfcommRawStream(Socket tcpSock, InputStream tcpIn, ClientWriter out, String macRaw, String uuidStr) {
        String mac = macRaw.toUpperCase(Locale.US);
        if (adapter == null || !adapter.isEnabled() || !hasConnectPermission()) {
            out.send("ERR RFCOMM_RAW BT_OFF");
            out.close();
            return;
        }
        BluetoothSocket btSock = null;
        try {
            if (hasScanPermission() && adapter.isDiscovering()) {
                try { adapter.cancelDiscovery(); } catch (Throwable ignored) { }
            }
            BluetoothDevice dev = adapter.getRemoteDevice(mac);
            UUID primaryUuid;
            try {
                primaryUuid = UUID.fromString(uuidStr);
            } catch (IllegalArgumentException e) {
                primaryUuid = IAP2_UUID;
            }
            btSock = connectRfcommWithFallback(dev, primaryUuid);
            BluetoothSocket prev = activeRawSockets.put(mac, btSock);
            if (prev != null && prev != btSock) {
                try { prev.close(); } catch (IOException ignored) { }
            }
            BtDevInfo info = upsertDevice(dev, null, Boolean.TRUE);
            if (info != null) broadcastDevice(info);

            out.send("OK RFCOMM_RAW");

            final BluetoothSocket activeBt = btSock;
            OutputStream tcpOut = tcpSock.getOutputStream();
            InputStream btIn = activeBt.getInputStream();
            OutputStream btOut = activeBt.getOutputStream();

            Thread tx = new Thread(() -> {
                byte[] buf = new byte[4096];
                try {
                    int n;
                    while ((n = tcpIn.read(buf)) > 0) {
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
            int n;
            while ((n = btIn.read(rxBuf)) > 0) {
                tcpOut.write(rxBuf, 0, n);
                tcpOut.flush();
            }
        } catch (Throwable t) {
            out.send("ERR RFCOMM_RAW " + sanitize(t.getMessage()));
        } finally {
            if (btSock != null) {
                activeRawSockets.remove(mac, btSock);
                try { btSock.close(); } catch (IOException ignored) { }
            }
            out.close();
        }
    }

    @SuppressLint("MissingPermission")
    private BluetoothSocket connectRfcommWithFallback(BluetoothDevice dev, UUID uuid) throws IOException {
        UUID[] tries = IAP2_UUID.equals(uuid) ? new UUID[]{IAP2_UUID, SPP_UUID} : new UUID[]{uuid, IAP2_UUID, SPP_UUID};
        IOException lastErr = null;
        for (UUID u : tries) {
            BluetoothSocket s = null;
            try {
                s = dev.createRfcommSocketToServiceRecord(u);
                s.connect();
                return s;
            } catch (IOException e1) {
                lastErr = e1;
                if (s != null) try { s.close(); } catch (IOException ignored) { }
                try {
                    s = dev.createInsecureRfcommSocketToServiceRecord(u);
                    s.connect();
                    return s;
                } catch (IOException e2) {
                    lastErr = e2;
                    if (s != null) try { s.close(); } catch (IOException ignored) { }
                }
            }
        }
        throw lastErr != null ? lastErr : new IOException("rfcomm_connect_failed");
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
                    BtDevInfo info = deviceTable.computeIfAbsent(mac, BtDevInfo::new);
                    info.name = name;
                    info.rssi = result.getRssi();
                    if (info.type == BluetoothDevice.DEVICE_TYPE_CLASSIC) {
                        info.type = BluetoothDevice.DEVICE_TYPE_LE;
                    }
                    broadcastDevice(info);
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
        if (adapter != null && adapter.isEnabled() && hasScanPermission()) {
            try {
                if (adapter.isDiscovering()) adapter.cancelDiscovery();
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
        for (Map.Entry<String, BluetoothSocket> e : activeRawSockets.entrySet()) {
            try { e.getValue().close(); } catch (IOException ignored) { }
        }
        activeRawSockets.clear();
        for (Map.Entry<Integer, GattSession> e : gattSessions.entrySet()) e.getValue().close();
        gattSessions.clear();
    }

    private static final class ClientWriter {
        private final Socket socket;
        private final Object lock = new Object();

        ClientWriter(Socket socket) { this.socket = socket; }

        void send(String line) {
            synchronized (lock) {
                try {
                    OutputStream os = socket.getOutputStream();
                    os.write((line + "\n").getBytes(StandardCharsets.UTF_8));
                    os.flush();
                } catch (IOException ignored) {
                }
            }
        }

        void close() {
            try { socket.close(); } catch (IOException ignored) { }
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
