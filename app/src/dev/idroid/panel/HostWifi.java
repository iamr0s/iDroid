// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.annotation.SuppressLint;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.wifi.ScanResult;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;
import android.net.wifi.WifiNetworkSpecifier;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;

import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.lang.reflect.Method;
import java.net.Inet4Address;
import java.net.Inet6Address;
import java.net.InetAddress;
import java.net.NetworkInterface;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Enumeration;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CopyOnWriteArraySet;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;

/**
 * Non-root Android Wi-Fi compatibility bridge on 127.0.0.1:27045.
 * Supports persistent subscribe/unsubscribe event streams ("EVENT_WIFI {...}") as well as
 * state, scan, set_power, connect, and disconnect RPCs so all forked guest iOS processes
 * stay synchronized in real time with host Wi-Fi power, link/SSID/BSSID/IP, and scan updates.
 */
final class HostWifi {
    private static final String TAG = "iDroid";
    static final int PORT = 27045;
    private static final ExecutorService ASYNC_TX = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "wifi-async-tx");
        t.setDaemon(true);
        return t;
    });
    private static final ExecutorService WIFI_CONNECT_EXEC = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "wifi-shizuku-connect");
        t.setDaemon(true);
        return t;
    });

    private static HostWifi instance;

    static synchronized HostWifi getInstance(Context context) {
        if (instance == null) {
            instance = new HostWifi(context.getApplicationContext());
        }
        return instance;
    }

    private final Context context;
    private final WifiManager wifi;
    private final ConnectivityManager cm;
    private final HandlerThread netCbThread;
    private final Handler netCbHandler;
    private final CopyOnWriteArraySet<ClientWriter> subscribers = new CopyOnWriteArraySet<>();
    private final CopyOnWriteArraySet<CountDownLatch> pendingScanLatches = new CopyOnWriteArraySet<>();

    private volatile boolean running;
    private volatile boolean receiverRegistered;
    private volatile boolean monitorRegistered;
    private volatile Boolean virtualPowerOverride;
    private volatile Boolean lastObservedHwEnabled;
    private volatile List<ScanResult> cachedScanResults = Collections.emptyList();
    private volatile String cachedStateJson;
    private volatile long cachedStateAtMs;
    private volatile String cachedScanJson;
    private volatile long cachedScanAtMs;
    private volatile long lastActiveScanAtMs;
    private volatile String lastBroadcastCoreKey;
    private volatile Network requestedNetwork;
    private volatile String requestedSsid = "";
    private volatile String pendingAssocSsid = "";
    private volatile boolean shizukuConnectActive = false;
    private volatile String lastAssocSsid = "";
    private volatile int lastAssocResult = 1;
    private volatile int assocSeq = 0;
    private WifiManager.MulticastLock multicastLock;
    private ServerSocket server;
    private Thread acceptThread;
    private ConnectivityManager.NetworkCallback activeNetworkCb;

    private final BroadcastReceiver scanReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context ctx, Intent intent) {
            String act = intent != null ? intent.getAction() : null;
            if (WifiManager.SCAN_RESULTS_AVAILABLE_ACTION.equals(act)) {
                boolean updated = refreshScanCache(false);
                for (CountDownLatch latch : pendingScanLatches) {
                    latch.countDown();
                }
                pendingScanLatches.clear();
                if (updated) {
                    broadcastWifiEvent(true, true);
                }
            } else if (WifiManager.WIFI_STATE_CHANGED_ACTION.equals(act)) {
                int st = intent.getIntExtra(WifiManager.EXTRA_WIFI_STATE, WifiManager.WIFI_STATE_UNKNOWN);
                if (st == WifiManager.WIFI_STATE_ENABLED || st == WifiManager.WIFI_STATE_DISABLED) {
                    boolean hwNow = (st == WifiManager.WIFI_STATE_ENABLED);
                    Boolean prevHw = lastObservedHwEnabled;
                    lastObservedHwEnabled = hwNow;
                    if (prevHw == null || prevHw != hwNow) {
                        // Real host Android Wi-Fi toggled: sync guest power state to host hardware state.
                        virtualPowerOverride = null;
                    }
                    if (hwNow) {
                        acquireMulticastLockIfNeeded();
                        refreshScanCache(false);
                    } else {
                        releaseMulticastLock();
                        cachedScanJson = null;
                    }
                    cachedStateJson = null;
                    broadcastWifiEvent(false, true);
                }
            } else {
                cachedStateJson = null;
                broadcastWifiEvent(false, false);
            }
        }
    };

    private final ConnectivityManager.NetworkCallback passiveWifiMonitor =
            new ConnectivityManager.NetworkCallback() {
                @Override
                public void onAvailable(Network network) {
                    cachedStateJson = null;
                    broadcastWifiEvent(false, false);
                }

                @Override
                public void onLost(Network network) {
                    if (network != null && network.equals(requestedNetwork)) {
                        requestedNetwork = null;
                        requestedSsid = "";
                    }
                    cachedStateJson = null;
                    broadcastWifiEvent(false, false);
                }

                @Override
                public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
                    cachedStateJson = null;
                    broadcastWifiEvent(false, false);
                }

                @Override
                public void onLinkPropertiesChanged(Network network, LinkProperties lp) {
                    cachedStateJson = null;
                    broadcastWifiEvent(false, false);
                }
            };

    HostWifi(Context context) {
        this.context = context.getApplicationContext();
        this.wifi = (WifiManager) this.context.getSystemService(Context.WIFI_SERVICE);
        this.cm = (ConnectivityManager) this.context.getSystemService(Context.CONNECTIVITY_SERVICE);
        this.netCbThread = new HandlerThread("wifi-net-cb");
        this.netCbThread.setDaemon(true);
        this.netCbThread.start();
        this.netCbHandler = new Handler(this.netCbThread.getLooper());
        if (this.wifi != null) {
            try {
                this.lastObservedHwEnabled = this.wifi.isWifiEnabled();
            } catch (Throwable ignored) {
            }
        }
        HostShizuku.addListener((granted, resolvedBtMac) -> {
            cachedStateJson = null;
            boolean updated = refreshScanCache(granted);
            broadcastWifiEvent(updated, true);
        });
    }

    void start() {
        if (running) return;
        running = true;
        acquireMulticastLockIfNeeded();
        registerScanReceiverIfNeeded();
        registerPassiveWifiMonitorIfNeeded();
        refreshScanCache(true);
        acceptThread = new Thread(this::acceptLoop, "wifi-bridge");
        acceptThread.start();
    }

    void onPermissionsGranted() {
        cachedStateJson = null;
        boolean updated = refreshScanCache(true);
        broadcastWifiEvent(updated, true);
    }

    void stop() {
        running = false;
        if (receiverRegistered) {
            receiverRegistered = false;
            try { context.unregisterReceiver(scanReceiver); } catch (Throwable ignored) { }
        }
        if (monitorRegistered && cm != null) {
            monitorRegistered = false;
            try { cm.unregisterNetworkCallback(passiveWifiMonitor); } catch (Throwable ignored) { }
        }
        releaseRequestedNetwork();
        releaseMulticastLock();
        for (ClientWriter w : subscribers) {
            w.close();
        }
        subscribers.clear();
        ServerSocket s = server;
        server = null;
        if (s != null) {
            try { s.close(); } catch (IOException ignored) { }
        }
        if (acceptThread != null) acceptThread.interrupt();
    }

    private synchronized void acquireMulticastLockIfNeeded() {
        if (wifi == null) return;
        try {
            if (multicastLock == null) {
                multicastLock = wifi.createMulticastLock("idroid-mdns");
                multicastLock.setReferenceCounted(false);
            }
            if (!multicastLock.isHeld()) {
                multicastLock.acquire();
            }
        } catch (Throwable t) {
            Log.w(TAG, "cannot acquire Wi-Fi MulticastLock", t);
        }
    }

    private synchronized void releaseMulticastLock() {
        try {
            if (multicastLock != null && multicastLock.isHeld()) {
                multicastLock.release();
            }
        } catch (Throwable ignored) {
        }
    }

    private void registerScanReceiverIfNeeded() {
        if (receiverRegistered) return;
        IntentFilter f = new IntentFilter(WifiManager.SCAN_RESULTS_AVAILABLE_ACTION);
        f.addAction(WifiManager.WIFI_STATE_CHANGED_ACTION);
        f.addAction(WifiManager.NETWORK_STATE_CHANGED_ACTION);
        try {
            if (Build.VERSION.SDK_INT >= 33) {
                context.registerReceiver(scanReceiver, f, Context.RECEIVER_EXPORTED);
            } else {
                context.registerReceiver(scanReceiver, f);
            }
            receiverRegistered = true;
        } catch (Throwable ignored) {
        }
    }

    private void registerPassiveWifiMonitorIfNeeded() {
        if (monitorRegistered || cm == null) return;
        try {
            NetworkRequest req = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                    .build();
            cm.registerNetworkCallback(req, passiveWifiMonitor);
            monitorRegistered = true;
        } catch (Throwable ignored) {
        }
    }

    private boolean isEffectiveEnabled() {
        boolean hw = false;
        if (wifi != null) {
            try { hw = wifi.isWifiEnabled(); } catch (Throwable ignored) { }
        }
        Boolean ov = virtualPowerOverride;
        return ov != null ? ov : hw;
    }

    private boolean canReadScanResults() {
        if (wifi == null) return false;
        try {
            if (wifi.isWifiEnabled()) return true;
        } catch (Throwable ignored) {
        }
        try {
            return wifi.isScanAlwaysAvailable();
        } catch (Throwable ignored) {
            return false;
        }
    }

    @SuppressWarnings("deprecation")
    private boolean triggerPrivilegedOrStandardScan() {
        lastActiveScanAtMs = SystemClock.elapsedRealtime();
        if (HostShizuku.startWifiScan()) {
            return true;
        }
        if (wifi != null) {
            try {
                return wifi.startScan();
            } catch (Throwable ignored) {
            }
        }
        return false;
    }

    @SuppressLint("MissingPermission")
    @SuppressWarnings("deprecation")
    private boolean refreshScanCache(boolean triggerActiveScan) {
        if (!canReadScanResults() || (!hasLocationOrNearbyWifi() && !HostShizuku.isAvailable())) return false;
        if (triggerActiveScan) {
            long now = SystemClock.elapsedRealtime();
            long minInterval = HostShizuku.isAvailable() ? 1500L : 8000L;
            if (now - lastActiveScanAtMs >= minInterval) {
                triggerPrivilegedOrStandardScan();
            }
        }
        try {
            List<ScanResult> res = wifi.getScanResults();
            if (res != null && !res.isEmpty()) {
                cachedScanResults = new ArrayList<>(res);
                cachedScanJson = null;
                return true;
            }
        } catch (Throwable ignored) {
        }
        return false;
    }

    private boolean hasLocationOrNearbyWifi() {
        boolean fine = context.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
                == PackageManager.PERMISSION_GRANTED;
        if (Build.VERSION.SDK_INT >= 33) {
            boolean nearby = context.checkSelfPermission(Manifest.permission.NEARBY_WIFI_DEVICES)
                    == PackageManager.PERMISSION_GRANTED;
            return fine || nearby;
        }
        return fine;
    }

    private static String extractCoreStateKey(String stateJson) {
        if (stateJson == null) return "";
        // Exclude fluctuating RSSI and link_speed so 1 dBm signal jitter never triggers event storms.
        return jsonBool(stateJson, "enabled", false) + "|"
                + jsonBool(stateJson, "hw_enabled", false) + "|"
                + jsonBool(stateJson, "connected", false) + "|"
                + jsonString(stateJson, "ssid") + "|"
                + jsonString(stateJson, "bssid") + "|"
                + jsonString(stateJson, "ip") + "|"
                + jsonString(stateJson, "ipv6") + "|"
                + jsonString(stateJson, "ifname") + "|"
                + jsonString(stateJson, "security") + "|"
                + jsonString(stateJson, "bt_mac") + "|"
                + jsonInt(stateJson, "assoc_seq", 0);
    }

    private void broadcastWifiEvent(boolean scanUpdated, boolean force) {
        if (subscribers.isEmpty()) return;
        cachedStateJson = null;
        String core = handleState();
        String coreKey = extractCoreStateKey(core);
        if (!force && !scanUpdated && coreKey.equals(lastBroadcastCoreKey)) {
            return;
        }
        lastBroadcastCoreKey = coreKey;
        String ev = buildEventLine(core, scanUpdated, false);
        if (CarPlayTrace.isEnabled()) {
            CarPlayTrace.log("WIFI_STATE", "RX", "EVENT_WIFI", core);
        }
        for (ClientWriter w : subscribers) {
            w.send(ev);
        }
    }

    private static String buildEventLine(String stateJson, boolean scanUpdated, boolean initial) {
        if (stateJson != null && stateJson.endsWith("}")) {
            return "EVENT_WIFI " + stateJson.substring(0, stateJson.length() - 1)
                    + ",\"scan_updated\":" + scanUpdated
                    + ",\"initial\":" + initial + "}";
        }
        return "EVENT_WIFI {\"ok\":true,\"enabled\":false,\"connected\":false,\"scan_updated\":false,\"initial\":" + initial + "}";
    }

    private void acceptLoop() {
        try {
            ServerSocket ss = new ServerSocket(PORT, 16, InetAddress.getByName("127.0.0.1"));
            ss.setReuseAddress(true);
            server = ss;
            while (running) {
                Socket client = ss.accept();
                client.setTcpNoDelay(true);
                new Thread(() -> handleClient(client), "wifi-client").start();
            }
        } catch (IOException e) {
            if (running) Log.w(TAG, "wifi-bridge stopped: " + e.getMessage());
        }
    }

    private void handleClient(Socket sock) {
        ClientWriter writer = new ClientWriter(sock);
        try (BufferedReader in = new BufferedReader(new InputStreamReader(sock.getInputStream(), StandardCharsets.UTF_8))) {
            String line;
            while (running && (line = in.readLine()) != null) {
                line = line.trim();
                if (line.isEmpty()) continue;
                dispatch(line, writer);
            }
        } catch (IOException ignored) {
        } finally {
            subscribers.remove(writer);
            writer.close();
        }
    }

    private void dispatch(String json, ClientWriter out) {
        String op = jsonString(json, "op");
        if (op == null) {
            out.send("{\"ok\":false,\"error\":\"missing_op\"}");
            return;
        }
        if (CarPlayTrace.isEnabled() && !"state".equals(op)) {
            String safeJson = json.replaceAll("\"psk\"\\s*:\\s*\"[^\"]*\"", "\"psk\":\"<redacted>\"");
            CarPlayTrace.log("WIFI_CTRL", "TX", "OP_" + op.toUpperCase(java.util.Locale.US), safeJson);
        }
        switch (op) {
            case "subscribe": {
                subscribers.add(out);
                out.send("{\"ok\":true,\"subscribed\":true}");
                String cur = handleState();
                out.send(buildEventLine(cur, !cachedScanResults.isEmpty(), true));
                break;
            }
            case "unsubscribe": {
                subscribers.remove(out);
                out.send("{\"ok\":true,\"subscribed\":false}");
                break;
            }
            case "state":
                out.send(handleState());
                break;
            case "scan": {
                boolean passive = jsonBool(json, "passive", false);
                out.send(handleScan(passive));
                break;
            }
            case "set_power": {
                boolean wantOn = jsonBool(json, "on", true);
                out.send(handleSetPower(wantOn));
                break;
            }
            case "connect":
                out.send(handleConnect(
                        jsonString(json, "ssid"),
                        jsonString(json, "psk"),
                        jsonInt(json, "auth_upper", 0)));
                break;
            case "disconnect": {
                boolean hadReq = (activeNetworkCb != null || requestedNetwork != null);
                releaseRequestedNetwork();
                if (hadReq) {
                    broadcastWifiEvent(false, true);
                }
                out.send("{\"ok\":true}");
                break;
            }
            default:
                out.send("{\"ok\":false,\"error\":\"unsupported_op\"}");
                break;
        }
    }

    @SuppressWarnings("deprecation")
    private String handleSetPower(boolean wantOn) {
        virtualPowerOverride = wantOn;
        if (!wantOn) {
            releaseRequestedNetwork();
        }
        if (wifi != null) {
            boolean hwChanged = HostShizuku.setWifiEnabled(wantOn);
            if (!hwChanged) {
                try {
                    hwChanged = wifi.setWifiEnabled(wantOn);
                } catch (Throwable ignored) {
                }
            }
            if (hwChanged) {
                lastObservedHwEnabled = wantOn;
            }
        }
        boolean scanUpdated = false;
        if (wantOn) {
            scanUpdated = refreshScanCache(true) || !cachedScanResults.isEmpty();
        }
        cachedStateJson = null;
        broadcastWifiEvent(scanUpdated, true);
        return handleState();
    }

    @SuppressLint("MissingPermission")
    private String handleState() {
        if (wifi == null) {
            return "{\"ok\":true,\"enabled\":false,\"connected\":false,\"ssid\":\"\",\"bssid\":\"00:00:00:00:00:00\",\"rssi\":-100,\"freq\":0,\"channel\":0,\"link_speed\":0,\"ip\":\"0.0.0.0\"}";
        }
        long now = SystemClock.elapsedRealtime();
        String snap = cachedStateJson;
        if (snap != null && (now - cachedStateAtMs) < 1000L) {
            return snap;
        }
        boolean hwEnabled = false;
        try { hwEnabled = wifi.isWifiEnabled(); } catch (Throwable ignored) { }
        boolean enabled = isEffectiveEnabled();
        String ssid = "";
        String bssid = "00:00:00:00:00:00";
        String security = "WPA2";
        String ipv6 = "";
        String ifname = "wlan0";
        int rssi = -100;
        int freq = 0;
        int linkSpeed = 0;
        int ipInt = 0;
        int wifiNetId = 0;
        boolean connected = false;

        if (enabled) {
            WifiInfo connInfo = getConnectionWifiInfo();
            Network reqNet = requestedNetwork;
            Network wifiNet = reqNet != null ? reqNet : findBestWifiNetwork(connInfo);
            wifiNetId = extractNetId(wifiNet);
            WifiInfo transInfo = getTransportWifiInfoFor(wifiNet);
            // When requestedNetwork is bound (e.g. WifiNetworkSpecifier SoftAP), keep all L2/L3
            // attributes coherent with requestedNetwork; otherwise prefer primary WifiInfo matching wifiNet.
            WifiInfo primary;
            if (reqNet != null) {
                primary = transInfo != null ? transInfo : connInfo;
            } else if (transInfo != null && (connInfo == null || !isValidSsid(connInfo.getSSID()))) {
                primary = transInfo;
            } else {
                primary = connInfo != null ? connInfo : transInfo;
            }

            if (reqNet != null) {
                connected = true;
                if (!requestedSsid.isEmpty()) ssid = requestedSsid;
            } else if (hwEnabled && connInfo != null
                    && (connInfo.getNetworkId() != -1 || isValidSsid(connInfo.getSSID()) || isValidBssid(connInfo.getBSSID()))) {
                connected = true;
            } else if (hwEnabled && wifiNet != null) {
                connected = true;
            }

            if (connected) {
                if (ssid.isEmpty()) {
                    if (primary != null && isValidSsid(primary.getSSID())) {
                        ssid = stripQuotes(primary.getSSID());
                    } else if (transInfo != null && isValidSsid(transInfo.getSSID())) {
                        ssid = stripQuotes(transInfo.getSSID());
                    } else if (connInfo != null && isValidSsid(connInfo.getSSID())) {
                        ssid = stripQuotes(connInfo.getSSID());
                    }
                }
                if (primary != null && isValidBssid(primary.getBSSID())) {
                    bssid = primary.getBSSID();
                } else if (transInfo != null && isValidBssid(transInfo.getBSSID())) {
                    bssid = transInfo.getBSSID();
                } else if (connInfo != null && isValidBssid(connInfo.getBSSID())) {
                    bssid = connInfo.getBSSID();
                }
                if (primary != null) {
                    rssi = primary.getRssi();
                    freq = primary.getFrequency();
                    linkSpeed = primary.getLinkSpeed();
                    if (reqNet == null) {
                        ipInt = primary.getIpAddress();
                    }
                }
                if ((rssi <= -120 || freq <= 0) && transInfo != null && transInfo != primary) {
                    if (rssi <= -120 && transInfo.getRssi() > -120) rssi = transInfo.getRssi();
                    if (freq <= 0 && transInfo.getFrequency() > 0) freq = transInfo.getFrequency();
                    if (linkSpeed <= 0 && transInfo.getLinkSpeed() > 0) linkSpeed = transInfo.getLinkSpeed();
                }
                if (wifiNet != null && cm != null) {
                    int lpIp = getIpv4FromLinkProperties(wifiNet);
                    if (reqNet != null || ipInt == 0) {
                        if (lpIp != 0) ipInt = lpIp;
                    }
                    String lpIf = getIfnameFromLinkProperties(wifiNet);
                    if (!lpIf.isEmpty()) ifname = lpIf;
                    ipv6 = getIpv6LinkLocalFromLinkProperties(wifiNet);
                }
                if (ipInt == 0 && primary != null) {
                    ipInt = primary.getIpAddress();
                }
                if (ipv6.isEmpty() && !ifname.isEmpty()) {
                    ipv6 = getIpv6LinkLocalFromInterface(ifname);
                }
                List<ScanResult> snapScan = cachedScanResults;
                if ((snapScan == null || snapScan.isEmpty()) && ssid.isEmpty() && hasLocationOrNearbyWifi()) {
                    refreshScanCache(false);
                    snapScan = cachedScanResults;
                }
                ScanResult matchedSr = findMatchingScanResult(snapScan, ssid, bssid, freq);
                if (matchedSr != null) {
                    if (ssid.isEmpty() && matchedSr.SSID != null && !matchedSr.SSID.isEmpty()) {
                        ssid = matchedSr.SSID;
                    }
                    if (!isValidBssid(bssid) && isValidBssid(matchedSr.BSSID)) {
                        bssid = matchedSr.BSSID;
                    }
                    if (freq <= 0 && matchedSr.frequency > 0) {
                        freq = matchedSr.frequency;
                    }
                    if ((rssi <= -100 || rssi >= 0) && matchedSr.level < 0 && matchedSr.level > -100) {
                        rssi = matchedSr.level;
                    }
                    security = securityOf(matchedSr.capabilities);
                }
                if (rssi <= -100 || rssi >= 0) rssi = -55;
                if (freq <= 0) freq = 2412;
                if (linkSpeed <= 0) linkSpeed = 72;

                String pend = pendingAssocSsid;
                if (!pend.isEmpty() && pend.equals(ssid)) {
                    boolean l3Ready = (ipInt != 0) || !ipv6.isEmpty();
                    if (l3Ready) {
                        if (shizukuConnectActive && primary != null && primary.getNetworkId() >= 0) {
                            int nid = primary.getNetworkId();
                            shizukuConnectActive = false;
                            ASYNC_TX.execute(() -> HostShizuku.disableWifiAutojoin(nid));
                        }
                        pendingAssocSsid = "";
                        lastAssocSsid = ssid;
                        lastAssocResult = 1;
                        assocSeq++;
                    }
                }
            }
        }
        int channel = freqToChannel(freq);
        String btMac = HostShizuku.resolveBluetoothMac(context);
        String ip = String.format("%d.%d.%d.%d", ipInt & 0xff, (ipInt >> 8) & 0xff, (ipInt >> 16) & 0xff, (ipInt >> 24) & 0xff);
        String json = "{\"ok\":true,\"enabled\":" + enabled
                + ",\"hw_enabled\":" + hwEnabled
                + ",\"connected\":" + connected
                + ",\"ssid\":\"" + esc(ssid) + "\""
                + ",\"bssid\":\"" + esc(bssid) + "\""
                + ",\"bt_mac\":\"" + esc(btMac != null ? btMac : "") + "\""
                + ",\"security\":\"" + esc(security) + "\""
                + ",\"rssi\":" + rssi
                + ",\"freq\":" + freq
                + ",\"channel\":" + channel
                + ",\"link_speed\":" + linkSpeed
                + ",\"ip\":\"" + ip + "\""
                + ",\"ipv6\":\"" + esc(ipv6) + "\""
                + ",\"ifname\":\"" + esc(ifname) + "\""
                + ",\"net_id\":" + wifiNetId
                + ",\"assoc_pending\":" + (!pendingAssocSsid.isEmpty())
                + ",\"assoc_seq\":" + assocSeq
                + ",\"assoc_result\":" + lastAssocResult
                + ",\"assoc_ssid\":\"" + esc(lastAssocSsid) + "\""
                + ",\"perm\":" + hasLocationOrNearbyWifi() + "}";
        cachedStateJson = json;
        cachedStateAtMs = now;
        return json;
    }

    private static int extractNetId(Network net) {
        if (net == null) return 0;
        try {
            long h = net.getNetworkHandle();
            if ((h & 0xffffffffL) == 0xfacadeL) {
                int id = (int) (h >>> 32);
                if (id > 0) return id;
            }
        } catch (Throwable ignored) {
        }
        try {
            int id = Integer.parseInt(net.toString());
            if (id > 0) return id;
        } catch (Throwable ignored) {
        }
        return 0;
    }

    private static boolean isValidSsid(String raw) {
        if (raw == null) return false;
        String s = stripQuotes(raw).trim();
        return !s.isEmpty() && !"<unknown ssid>".equalsIgnoreCase(s);
    }

    private static boolean isValidBssid(String mac) {
        return mac != null && !mac.isEmpty()
                && !"02:00:00:00:00:00".equals(mac)
                && !"00:00:00:00:00:00".equals(mac);
    }

    @SuppressLint("MissingPermission")
    @SuppressWarnings("deprecation")
    private WifiInfo getConnectionWifiInfo() {
        WifiInfo priv = HostShizuku.getPrivilegedConnectionInfo();
        if (priv != null && (isValidSsid(priv.getSSID()) || priv.getNetworkId() != -1)) {
            return priv;
        }
        if (wifi == null) return priv;
        try {
            WifiInfo std = wifi.getConnectionInfo();
            return std != null ? std : priv;
        } catch (Throwable ignored) {
            return priv;
        }
    }

    private static boolean isPrimaryWifiInfo(WifiInfo wi) {
        if (wi == null || Build.VERSION.SDK_INT < 31) return false;
        try {
            Method m = WifiInfo.class.getMethod("isPrimary");
            Object r = m.invoke(wi);
            return r instanceof Boolean && (Boolean) r;
        } catch (Throwable ignored) {
            return false;
        }
    }

    /**
     * Scores all TRANSPORT_WIFI networks so Dual-Wi-Fi devices (e.g. Xiaomi HyperOS wlan0 + wlan2,
     * where unvalidated CarPlay SoftAP sits on primary wlan0 while secondary/local wlan2 appears
     * first in cm.getAllNetworks()) always pick the true primary Wi-Fi interface with fe80::.
     */
    private Network findBestWifiNetwork(WifiInfo connInfo) {
        if (cm == null) return null;
        try {
            int connIp = connInfo != null ? connInfo.getIpAddress() : 0;
            String connBssid = (connInfo != null && isValidBssid(connInfo.getBSSID())) ? connInfo.getBSSID() : "";
            String connSsid = (connInfo != null && isValidSsid(connInfo.getSSID())) ? stripQuotes(connInfo.getSSID()) : "";
            Network active = cm.getActiveNetwork();
            Network best = null;
            int bestScore = Integer.MIN_VALUE;

            for (Network net : cm.getAllNetworks()) {
                NetworkCapabilities caps = cm.getNetworkCapabilities(net);
                if (caps == null || !caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) continue;

                int score = 0;
                String ifn = getIfnameFromLinkProperties(net);
                int netIp = getIpv4FromLinkProperties(net);
                String ll6 = getIpv6LinkLocalFromLinkProperties(net);
                if (ll6.isEmpty() && !ifn.isEmpty()) {
                    ll6 = getIpv6LinkLocalFromInterface(ifn);
                }

                if ("wlan0".equals(ifn)) score += 100;
                else if (ifn.startsWith("wlan") && !"wlan0".equals(ifn)) score -= 60;

                if (connIp != 0 && netIp == connIp) score += 220;
                if (!ll6.isEmpty()) score += 35;
                if (caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)) score += 45;
                if (net.equals(active)) score += 25;

                if (Build.VERSION.SDK_INT >= 29 && caps.getTransportInfo() instanceof WifiInfo) {
                    WifiInfo ti = (WifiInfo) caps.getTransportInfo();
                    score += 30;
                    if (isPrimaryWifiInfo(ti)) score += 200;
                    if (!connBssid.isEmpty() && ti.getBSSID() != null && connBssid.equalsIgnoreCase(ti.getBSSID())) {
                        score += 180;
                    }
                    if (!connSsid.isEmpty() && isValidSsid(ti.getSSID()) && connSsid.equals(stripQuotes(ti.getSSID()))) {
                        score += 120;
                    }
                }

                if (score > bestScore) {
                    bestScore = score;
                    best = net;
                }
            }
            if (best != null) return best;
            if (active != null) {
                NetworkCapabilities caps = cm.getNetworkCapabilities(active);
                if (caps != null && caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) return active;
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private WifiInfo getTransportWifiInfoFor(Network wifiNet) {
        if (cm == null || wifiNet == null || Build.VERSION.SDK_INT < 29) return null;
        try {
            NetworkCapabilities caps = cm.getNetworkCapabilities(wifiNet);
            if (caps != null && caps.getTransportInfo() instanceof WifiInfo) {
                return (WifiInfo) caps.getTransportInfo();
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private WifiInfo getTransportWifiInfo() {
        Network wifiNet = requestedNetwork != null ? requestedNetwork : findBestWifiNetwork(getConnectionWifiInfo());
        return getTransportWifiInfoFor(wifiNet);
    }

    private static ScanResult findMatchingScanResult(List<ScanResult> list, String ssid, String bssid, int freq) {
        if (list == null || list.isEmpty()) return null;
        if (isValidBssid(bssid)) {
            for (ScanResult sr : list) {
                if (sr.BSSID != null && sr.BSSID.equalsIgnoreCase(bssid)) {
                    return sr;
                }
            }
        }
        if (ssid != null && !ssid.isEmpty()) {
            ScanResult best = null;
            for (ScanResult sr : list) {
                if (ssid.equals(sr.SSID)) {
                    if (best == null || sr.level > best.level) best = sr;
                }
            }
            if (best != null) return best;
        }
        if (freq > 0) {
            for (ScanResult sr : list) {
                if (sr.frequency == freq && sr.SSID != null && !sr.SSID.isEmpty()) {
                    return sr;
                }
            }
        }
        return null;
    }

    private String getIfnameFromLinkProperties(Network net) {
        try {
            LinkProperties lp = cm.getLinkProperties(net);
            if (lp != null && lp.getInterfaceName() != null && !lp.getInterfaceName().isEmpty()) {
                return lp.getInterfaceName();
            }
        } catch (Throwable ignored) {
        }
        return "";
    }

    private String getIpv6LinkLocalFromLinkProperties(Network net) {
        try {
            LinkProperties lp = cm.getLinkProperties(net);
            if (lp == null) return "";
            for (LinkAddress la : lp.getLinkAddresses()) {
                InetAddress addr = la.getAddress();
                if (addr instanceof Inet6Address && addr.isLinkLocalAddress()) {
                    String host = addr.getHostAddress();
                    if (host != null) {
                        int pct = host.indexOf('%');
                        return pct >= 0 ? host.substring(0, pct) : host;
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return "";
    }

    private String getIpv6LinkLocalFromInterface(String ifname) {
        if (ifname == null || ifname.isEmpty()) return "";
        try {
            NetworkInterface nif = NetworkInterface.getByName(ifname);
            if (nif == null) return "";
            Enumeration<InetAddress> addrs = nif.getInetAddresses();
            while (addrs.hasMoreElements()) {
                InetAddress addr = addrs.nextElement();
                if (addr instanceof Inet6Address && addr.isLinkLocalAddress()) {
                    String host = addr.getHostAddress();
                    if (host != null) {
                        int pct = host.indexOf('%');
                        return pct >= 0 ? host.substring(0, pct) : host;
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return "";
    }

    private int getIpv4FromLinkProperties(Network net) {
        try {
            LinkProperties lp = cm.getLinkProperties(net);
            if (lp == null) return 0;
            for (LinkAddress la : lp.getLinkAddresses()) {
                InetAddress addr = la.getAddress();
                if (addr instanceof Inet4Address && !addr.isLoopbackAddress()) {
                    byte[] b = addr.getAddress();
                    if (b != null && b.length == 4) {
                        return (b[0] & 0xff)
                                | ((b[1] & 0xff) << 8)
                                | ((b[2] & 0xff) << 16)
                                | ((b[3] & 0xff) << 24);
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return 0;
    }

    @SuppressLint("MissingPermission")
    private WifiInfo getActiveWifiInfo() {
        WifiInfo conn = getConnectionWifiInfo();
        if (conn != null && (isValidSsid(conn.getSSID()) || conn.getNetworkId() != -1)) {
            return conn;
        }
        WifiInfo trans = getTransportWifiInfo();
        return trans != null ? trans : conn;
    }

    private static long newestScanAgeMs(List<ScanResult> list, long nowElapsedMs) {
        if (list == null || list.isEmpty()) return Long.MAX_VALUE;
        long newestMs = 0L;
        for (ScanResult sr : list) {
            if (sr != null && sr.timestamp > 0L) {
                long ms = sr.timestamp / 1000L;
                if (ms > newestMs) newestMs = ms;
            }
        }
        if (newestMs <= 0L) return Long.MAX_VALUE;
        return Math.max(0L, nowElapsedMs - newestMs);
    }

    @SuppressLint("MissingPermission")
    @SuppressWarnings("deprecation")
    private String handleScan(boolean passive) {
        if (wifi == null || !isEffectiveEnabled()) {
            return "{\"ok\":true,\"networks\":[]}";
        }
        long now = SystemClock.elapsedRealtime();
        String snapJson = cachedScanJson;
        if (passive && snapJson != null) {
            return snapJson;
        }
        List<ScanResult> raw = Collections.emptyList();
        if (canReadScanResults() && (hasLocationOrNearbyWifi() || HostShizuku.isAvailable())) {
            List<ScanResult> initial = null;
            try {
                initial = wifi.getScanResults();
            } catch (Throwable ignored) {
            }
            long ageMs = newestScanAgeMs(initial, now);
            if (!passive && ageMs > 3500L) {
                CountDownLatch latch = new CountDownLatch(1);
                pendingScanLatches.add(latch);
                try {
                    boolean triggered = triggerPrivilegedOrStandardScan();
                    if (triggered) {
                        latch.await(2800L, TimeUnit.MILLISECONDS);
                    }
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                } finally {
                    pendingScanLatches.remove(latch);
                }
                now = SystemClock.elapsedRealtime();
            } else if (!passive && snapJson != null && (now - cachedScanAtMs) < 1500L) {
                return snapJson;
            }
            try {
                List<ScanResult> latest = wifi.getScanResults();
                if (latest != null && !latest.isEmpty()) {
                    cachedScanResults = new ArrayList<>(latest);
                    raw = latest;
                } else if (initial != null && !initial.isEmpty()) {
                    cachedScanResults = new ArrayList<>(initial);
                    raw = initial;
                } else {
                    raw = cachedScanResults;
                }
            } catch (SecurityException ignored) {
                raw = cachedScanResults;
            }
        } else {
            raw = cachedScanResults;
        }
        if (raw == null) raw = Collections.emptyList();

        // Deduplicate by SSID, keeping the strongest AP per SSID.
        Map<String, ScanResult> best = new LinkedHashMap<>();
        for (ScanResult sr : raw) {
            String ssid = sr.SSID;
            if (ssid == null || ssid.isEmpty()) continue;
            ScanResult prev = best.get(ssid);
            if (prev == null || sr.level > prev.level) best.put(ssid, sr);
        }
        List<ScanResult> sorted = new ArrayList<>(best.values());
        sorted.sort((a, b) -> Integer.compare(b.level, a.level));

        String activeSsid = "";
        String activeBssid = "02:00:00:00:00:01";
        int activeRssi = -55;
        int activeFreq = 2412;
        boolean hwEnabled = false;
        try { hwEnabled = wifi.isWifiEnabled(); } catch (Throwable ignored) { }
        if (hwEnabled) {
            WifiInfo info = getActiveWifiInfo();
            if (info != null) {
                String rawSsid = info.getSSID();
                if (isValidSsid(rawSsid)) {
                    activeSsid = stripQuotes(rawSsid);
                }
                if (isValidBssid(info.getBSSID())) {
                    activeBssid = info.getBSSID();
                }
                if (info.getRssi() > -120 && info.getRssi() < 0) activeRssi = info.getRssi();
                if (info.getFrequency() > 0) activeFreq = info.getFrequency();
            }
        }

        StringBuilder sb = new StringBuilder("{\"ok\":true,\"networks\":[");
        boolean first = true;
        int count = 0;
        if (!activeSsid.isEmpty() && !best.containsKey(activeSsid)) {
            first = false;
            count++;
            sb.append("{\"ssid\":\"").append(esc(activeSsid))
              .append("\",\"bssid\":\"").append(esc(activeBssid))
              .append("\",\"rssi\":").append(activeRssi)
              .append(",\"freq\":").append(activeFreq)
              .append(",\"channel\":").append(Math.max(1, freqToChannel(activeFreq)))
              .append(",\"security\":\"WPA2\"}");
        }
        for (ScanResult sr : sorted) {
            if (count++ >= 48) break;
            if (!first) sb.append(',');
            first = false;
            String sec = securityOf(sr.capabilities);
            sb.append("{\"ssid\":\"").append(esc(sr.SSID))
              .append("\",\"bssid\":\"").append(esc(sr.BSSID != null ? sr.BSSID : "00:00:00:00:00:00"))
              .append("\",\"rssi\":").append(sr.level)
              .append(",\"freq\":").append(sr.frequency)
              .append(",\"channel\":").append(freqToChannel(sr.frequency))
              .append(",\"security\":\"").append(sec).append("\"}");
        }
        sb.append("]}");
        String outJson = sb.toString();
        cachedScanJson = outJson;
        cachedScanAtMs = now;
        return outJson;
    }

    @SuppressWarnings("deprecation")
    private String handleConnect(String ssid, String psk, int authUpper) {
        if (ssid == null || ssid.isEmpty()) return "{\"ok\":false,\"error\":\"missing_ssid\"}";
        if (cm == null || Build.VERSION.SDK_INT < 29) {
            return "{\"ok\":false,\"error\":\"unsupported_android_version\"}";
        }
        acquireMulticastLockIfNeeded();
        virtualPowerOverride = Boolean.TRUE;
        if (wifi != null) {
            try {
                if (!wifi.isWifiEnabled()) {
                    if (!HostShizuku.setWifiEnabled(true)) {
                        wifi.setWifiEnabled(true);
                    }
                }
            } catch (Throwable ignored) {
            }
        }
        // Fast path: if Android is already associated with the target SSID, bind immediately
        // and signal APPLE80211_RESULT_SUCCESS (1) without popping a redundant chooser dialog.
        WifiInfo active = getActiveWifiInfo();
        String curSsid = (active != null && isValidSsid(active.getSSID())) ? stripQuotes(active.getSSID()) : "";
        if (ssid.equals(curSsid) || (requestedNetwork != null && ssid.equals(requestedSsid))) {
            Network net = requestedNetwork != null ? requestedNetwork : findBestWifiNetwork(active);
            boolean hasAddr = (net != null)
                    && (getIpv4FromLinkProperties(net) != 0 || !getIpv6LinkLocalFromLinkProperties(net).isEmpty());
            if (hasAddr || (active != null && active.getIpAddress() != 0)) {
                if (net != null && requestedNetwork != null) {
                    try { cm.bindProcessToNetwork(net); } catch (Throwable ignored) { }
                }
                pendingAssocSsid = "";
                lastAssocSsid = ssid;
                lastAssocResult = 1;
                assocSeq++;
                cachedStateJson = null;
                ASYNC_TX.execute(() -> broadcastWifiEvent(false, true));
                return "{\"ok\":true,\"status\":\"connected\"}";
            }
        }

        releaseRequestedNetwork();
        ScanResult sr = findMatchingScanResult(cachedScanResults, ssid, null, 0);
        String sec = sr != null ? securityOf(sr.capabilities) : "";
        final boolean seenInScan = (sr != null);
        final boolean pureSae = "WPA3".equals(sec)
                || (sec.isEmpty() && (authUpper & 0x11000) != 0 && (authUpper & 0x18) == 0);
        Log.i(TAG, "wifi-bridge: connect request ssid=" + ssid + " seenInScan=" + seenInScan
                + " pureSae=" + pureSae + " hasPsk=" + (psk != null && !psk.isEmpty())
                + " shizuku=" + HostShizuku.isAvailable());
        if (CarPlayTrace.isEnabled()) {
            CarPlayTrace.log("WIFI_CTRL", "INFO", "CONNECT_BEGIN",
                    "ssid=" + ssid + " seenInScan=" + seenInScan + " pureSae=" + pureSae
                            + " hasPsk=" + (psk != null && !psk.isEmpty())
                            + " authUpper=0x" + Integer.toHexString(authUpper)
                            + " shizuku=" + HostShizuku.isAvailable());
        }

        // Tier-1: Zero-popup primary wlan0 association via in-process Shizuku IWifiManager.connect.
        if (HostShizuku.isAvailable()) {
            pendingAssocSsid = ssid;
            lastAssocSsid = ssid;
            lastAssocResult = 0;
            shizukuConnectActive = true;
            cachedStateJson = null;
            WIFI_CONNECT_EXEC.execute(() -> {
                boolean ok = HostShizuku.connectWifiPrimary(ssid, psk, pureSae, false, 4000L);
                if (!ok && !seenInScan) {
                    CountDownLatch sl = new CountDownLatch(1);
                    pendingScanLatches.add(sl);
                    try {
                        if (triggerPrivilegedOrStandardScan()) {
                            sl.await(2500L, TimeUnit.MILLISECONDS);
                        }
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                    } finally {
                        pendingScanLatches.remove(sl);
                    }
                    ScanResult sr2 = findMatchingScanResult(cachedScanResults, ssid, null, 0);
                    ok = HostShizuku.connectWifiPrimary(ssid, psk, pureSae, sr2 == null, 4000L);
                }
                if (ok) {
                    Log.i(TAG, "wifi-bridge: Shizuku IWifiManager.connect dispatched for " + ssid);
                    cachedStateJson = null;
                    broadcastWifiEvent(false, true);
                } else {
                    Log.w(TAG, "wifi-bridge: Shizuku IWifiManager.connect failed for " + ssid + ", falling back to specifier");
                    shizukuConnectActive = false;
                    requestSpecifierFallback(ssid, psk, pureSae, false);
                }
            });
            return "{\"ok\":true,\"status\":\"connecting\"}";
        }

        return requestSpecifierFallback(ssid, psk, pureSae, false);
    }

    private String requestSpecifierFallback(String ssid, String psk, boolean pureSae, boolean hidden) {
        try {
            WifiNetworkSpecifier.Builder b = new WifiNetworkSpecifier.Builder().setSsid(ssid);
            if (hidden && Build.VERSION.SDK_INT >= 29) {
                b.setIsHiddenSsid(true);
            }
            if (psk != null && !psk.isEmpty()) {
                if (pureSae) {
                    b.setWpa3Passphrase(psk);
                } else {
                    b.setWpa2Passphrase(psk);
                }
            }
            NetworkRequest req = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                    .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                    .setNetworkSpecifier(b.build())
                    .build();
            pendingAssocSsid = ssid;
            lastAssocSsid = ssid;
            lastAssocResult = 0;
            ConnectivityManager.NetworkCallback cb = new ConnectivityManager.NetworkCallback() {
                @Override
                public void onAvailable(Network network) {
                    requestedNetwork = network;
                    requestedSsid = ssid;
                    pendingAssocSsid = "";
                    lastAssocSsid = ssid;
                    lastAssocResult = 1;
                    assocSeq++;
                    cachedStateJson = null;
                    cachedScanJson = null;
                    try {
                        cm.bindProcessToNetwork(network);
                    } catch (Throwable ignored) {
                    }
                    Log.i(TAG, "wifi-bridge: joined and bound to " + ssid);
                    broadcastWifiEvent(false, true);
                }

                @Override
                public void onLost(Network network) {
                    if (network != null && network.equals(requestedNetwork)) {
                        requestedNetwork = null;
                        requestedSsid = "";
                        try {
                            cm.bindProcessToNetwork(null);
                        } catch (Throwable ignored) {
                        }
                    }
                    cachedStateJson = null;
                    broadcastWifiEvent(false, true);
                }

                @Override
                public void onUnavailable() {
                    WifiInfo nowInfo = getActiveWifiInfo();
                    String nowSsid = (nowInfo != null && isValidSsid(nowInfo.getSSID()))
                            ? stripQuotes(nowInfo.getSSID()) : "";
                    requestedNetwork = null;
                    requestedSsid = "";
                    pendingAssocSsid = "";
                    lastAssocSsid = ssid;
                    lastAssocResult = ssid.equals(nowSsid) ? 1 : 2;
                    assocSeq++;
                    cachedStateJson = null;
                    Log.w(TAG, "wifi-bridge: requestNetwork unavailable for " + ssid + " (hostSsid=" + nowSsid + ")");
                    broadcastWifiEvent(false, true);
                }
            };
            activeNetworkCb = cb;
            cachedStateJson = null;
            if (Build.VERSION.SDK_INT >= 26 && netCbHandler != null) {
                cm.requestNetwork(req, cb, netCbHandler, 25000);
            } else {
                cm.requestNetwork(req, cb, 25000);
            }
            Log.i(TAG, "wifi-bridge: requested WifiNetworkSpecifier for " + ssid + " (pureSae=" + pureSae + ")");
            return "{\"ok\":true,\"status\":\"connecting\"}";
        } catch (Throwable t) {
            Log.e(TAG, "wifi-bridge: requestNetwork failed for " + ssid, t);
            pendingAssocSsid = "";
            lastAssocSsid = ssid;
            lastAssocResult = 2;
            assocSeq++;
            ASYNC_TX.execute(() -> broadcastWifiEvent(false, true));
            return "{\"ok\":false,\"error\":\"" + esc(t.getMessage() != null ? t.getMessage() : "connect_failed") + "\"}";
        }
    }

    private void releaseRequestedNetwork() {
        cachedStateJson = null;
        if (requestedNetwork != null && cm != null) {
            try { cm.bindProcessToNetwork(null); } catch (Throwable ignored) { }
        }
        requestedNetwork = null;
        requestedSsid = "";
        ConnectivityManager.NetworkCallback cb = activeNetworkCb;
        activeNetworkCb = null;
        if (cb != null && cm != null) {
            try { cm.unregisterNetworkCallback(cb); } catch (Throwable ignored) { }
        }
    }

    private static final class ClientWriter {
        private final Socket socket;
        private final Object lock = new Object();

        ClientWriter(Socket socket) { this.socket = socket; }

        void send(String line) {
            if (Looper.myLooper() == Looper.getMainLooper()) {
                ASYNC_TX.execute(() -> writeSync(line));
            } else {
                writeSync(line);
            }
        }

        private void writeSync(String line) {
            synchronized (lock) {
                try {
                    if (socket.isClosed()) return;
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

    private static String securityOf(String caps) {
        if (caps == null) return "OPEN";
        boolean hasSae = caps.contains("SAE") || caps.contains("WPA3");
        boolean hasPsk = caps.contains("PSK");
        if (hasSae && hasPsk) return "WPA3_TRANSITION";
        if (hasSae) return "WPA3";
        if (caps.contains("WPA2") || caps.contains("RSN") || hasPsk) return "WPA2";
        if (caps.contains("WPA")) return "WPA";
        if (caps.contains("WEP")) return "WEP";
        return "OPEN";
    }

    private static int freqToChannel(int freq) {
        if (freq == 2484) return 14;
        if (freq >= 2412 && freq <= 2472) return (freq - 2407) / 5;
        if (freq >= 5170 && freq <= 5825) return (freq - 5000) / 5;
        if (freq >= 5955 && freq <= 7115) return (freq - 5950) / 5;
        return 0;
    }

    private static String stripQuotes(String s) {
        if (s.length() >= 2 && s.startsWith("\"") && s.endsWith("\"")) {
            return s.substring(1, s.length() - 1);
        }
        return s;
    }

    private static String esc(String s) {
        if (s == null) return "";
        StringBuilder sb = new StringBuilder(s.length());
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '\\') sb.append("\\\\");
            else if (c == '"') sb.append("\\\"");
            else if (c == '\n') sb.append("\\n");
            else if (c == '\r') sb.append("\\r");
            else if (c >= 0x20) sb.append(c);
        }
        return sb.toString();
    }

    private static String jsonString(String json, String key) {
        String pat = "\"" + key + "\"";
        int idx = json.indexOf(pat);
        if (idx < 0) return null;
        int colon = json.indexOf(':', idx + pat.length());
        if (colon < 0) return null;
        int q1 = json.indexOf('"', colon + 1);
        if (q1 < 0) return null;
        StringBuilder sb = new StringBuilder();
        for (int i = q1 + 1; i < json.length(); i++) {
            char c = json.charAt(i);
            if (c == '\\' && i + 1 < json.length()) {
                sb.append(json.charAt(++i));
            } else if (c == '"') {
                return sb.toString();
            } else {
                sb.append(c);
            }
        }
        return null;
    }

    private static int jsonInt(String json, String key, int def) {
        String pat = "\"" + key + "\"";
        int idx = json.indexOf(pat);
        if (idx < 0) return def;
        int colon = json.indexOf(':', idx + pat.length());
        if (colon < 0) return def;
        int p = colon + 1;
        while (p < json.length() && Character.isWhitespace(json.charAt(p))) p++;
        int start = p;
        if (p < json.length() && (json.charAt(p) == '-' || json.charAt(p) == '+')) p++;
        while (p < json.length() && Character.isDigit(json.charAt(p))) p++;
        if (p == start) return def;
        try {
            return Integer.parseInt(json.substring(start, p));
        } catch (NumberFormatException e) {
            return def;
        }
    }

    private static boolean jsonBool(String json, String key, boolean def) {
        String pat = "\"" + key + "\"";
        int idx = json.indexOf(pat);
        if (idx < 0) return def;
        int colon = json.indexOf(':', idx + pat.length());
        if (colon < 0) return def;
        int p = colon + 1;
        while (p < json.length() && Character.isWhitespace(json.charAt(p))) p++;
        if (json.startsWith("true", p) || json.startsWith("1", p)) return true;
        if (json.startsWith("false", p) || json.startsWith("0", p)) return false;
        return def;
    }
}
