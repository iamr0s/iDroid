// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.annotation.SuppressLint;
import android.bluetooth.BluetoothAdapter;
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
import android.content.Context;
import android.content.pm.PackageManager;
import android.os.Build;
import android.util.Log;

import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Non-root Android Bluetooth compatibility bridge on 127.0.0.1:27044.
 * Exposes standard Android SDK capabilities (bonded device list, Classic Bluetooth RFCOMM
 * streams, BLE scanning, and BLE GATT read/write/notify) to guest daemon idroid-bt, while
 * gracefully ignoring unsupported low-level/Apple-proprietary operations.
 */
final class HostBluetooth {
    private static final String TAG = "iDroid";
    static final int PORT = 27044;
    private static final UUID CCCD_UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb");

    private final Context context;
    private final BluetoothAdapter adapter;
    private final AtomicInteger nextHandle = new AtomicInteger(1);
    private final ConcurrentHashMap<Integer, RfcommSession> rfcommSessions = new ConcurrentHashMap<>();
    private final ConcurrentHashMap<Integer, GattSession> gattSessions = new ConcurrentHashMap<>();

    private volatile boolean running;
    private ServerSocket server;
    private Thread acceptThread;
    private volatile ClientWriter activeClient;
    private volatile ScanCallback activeScan;

    HostBluetooth(Context context) {
        this.context = context.getApplicationContext();
        BluetoothManager bm = (BluetoothManager) this.context.getSystemService(Context.BLUETOOTH_SERVICE);
        this.adapter = bm != null ? bm.getAdapter() : BluetoothAdapter.getDefaultAdapter();
    }

    void start() {
        if (running) return;
        running = true;
        acceptThread = new Thread(this::acceptLoop, "bt-bridge");
        acceptThread.start();
    }

    void stop() {
        running = false;
        stopBleScan();
        closeAllSessions();
        ServerSocket s = server;
        server = null;
        if (s != null) {
            try { s.close(); } catch (IOException ignored) { }
        }
        if (acceptThread != null) acceptThread.interrupt();
    }

    private boolean hasConnectPermission() {
        if (Build.VERSION.SDK_INT < 31) return true;
        return context.checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED;
    }

    private boolean hasScanPermission() {
        if (Build.VERSION.SDK_INT < 31) return true;
        return context.checkSelfPermission(Manifest.permission.BLUETOOTH_SCAN) == PackageManager.PERMISSION_GRANTED;
    }

    private void acceptLoop() {
        try (ServerSocket ss = new ServerSocket(PORT, 4, InetAddress.getByName("127.0.0.1"))) {
            ss.setReuseAddress(true);
            server = ss;
            while (running) {
                Socket client = ss.accept();
                client.setTcpNoDelay(true);
                handleClient(client);
            }
        } catch (IOException e) {
            if (running) Log.w(TAG, "bt bridge listener stopped", e);
        }
    }

    private void handleClient(Socket client) {
        ClientWriter writer = new ClientWriter(client);
        activeClient = writer;
        try (BufferedReader in = new BufferedReader(new InputStreamReader(client.getInputStream(), StandardCharsets.UTF_8))) {
            String line;
            while (running && (line = in.readLine()) != null) {
                line = line.trim();
                if (line.isEmpty()) continue;
                dispatch(line, writer);
            }
        } catch (IOException ignored) {
        } finally {
            if (activeClient == writer) activeClient = null;
            stopBleScan();
            closeAllSessions();
            writer.close();
        }
    }

    @SuppressLint("MissingPermission")
    private void dispatch(String line, ClientWriter out) {
        String[] parts = line.split("\\s+");
        String cmd = parts[0];
        if ("STATE".equals(cmd)) {
            boolean present = adapter != null;
            boolean enabled = present && adapter.isEnabled();
            String name = (enabled && hasConnectPermission()) ? sanitize(adapter.getName()) : "";
            out.send("OK STATE " + (present ? 1 : 0) + " " + (enabled ? 1 : 0) + " "
                    + (hasConnectPermission() ? 1 : 0) + " " + (hasScanPermission() ? 1 : 0) + " " + name);
            return;
        }
        if (adapter == null || !adapter.isEnabled()) {
            out.send("ERR BT_OFF");
            return;
        }
        if ("BONDED".equals(cmd)) {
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
            startBleScan(out);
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
    private void openRfcomm(String mac, String uuidStr, ClientWriter out) {
        int handle = nextHandle.getAndIncrement();
        new Thread(() -> {
            BluetoothSocket sock = null;
            try {
                BluetoothDevice dev = adapter.getRemoteDevice(mac);
                UUID uuid = UUID.fromString(uuidStr);
                try {
                    sock = dev.createRfcommSocketToServiceRecord(uuid);
                    sock.connect();
                } catch (IOException primary) {
                    if (sock != null) try { sock.close(); } catch (IOException ignored) { }
                    sock = dev.createInsecureRfcommSocketToServiceRecord(uuid);
                    sock.connect();
                }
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
    private void startBleScan(ClientWriter out) {
        stopBleScan();
        BluetoothLeScanner scanner = adapter.getBluetoothLeScanner();
        if (scanner == null) { out.send("ERR NO_SCANNER"); return; }
        ScanCallback cb = new ScanCallback() {
            @Override
            public void onScanResult(int callbackType, ScanResult result) {
                if (result == null || result.getDevice() == null) return;
                ClientWriter w = activeClient;
                if (w == null) return;
                String name = hasConnectPermission() ? sanitize(result.getDevice().getName()) : "";
                if (name.isEmpty() && result.getScanRecord() != null) name = sanitize(result.getScanRecord().getDeviceName());
                w.send("BLE_FOUND " + result.getDevice().getAddress() + " " + result.getRssi() + " " + name);
            }
        };
        activeScan = cb;
        scanner.startScan(cb);
        out.send("OK BLE_SCAN_START");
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
