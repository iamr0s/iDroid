// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.MacAddress;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.RouteInfo;
import android.net.TransportInfo;
import android.net.wifi.ScanResult;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;
import android.net.wifi.WifiNetworkSpecifier;
import android.os.Build;
import android.provider.Settings;
import android.system.Os;
import android.util.Log;

import java.io.EOFException;
import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.Inet4Address;
import java.net.Inet6Address;
import java.net.InetAddress;
import java.net.NetworkInterface;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * Bidirectional Android client of ikernel's Wi-Fi bridge (kernel/wifi.h, kernel/hostlink.h):
 * - Streams live Wi-Fi link state ('IDWF', including IPv4, fe80:: IPv6 link-local, and host ifindex)
 *   and nearby AP scan batches ('IDWS', carrying real 802.11 Information Elements) into ikernel.
 * - Executes guest Apple80211 control commands ('IDWC': power, scan, associate, disassociate) via
 *   HostPrivilege (Direct Root / Shizuku) with standard Android SDK fallbacks.
 * - Serves <home>/wifi-bind.sock (SCM_RIGHTS) to bind guest LAN / Bonjour / AirPlay / CarPlay
 *   TCP & UDP sockets directly to the active Wi-Fi Network while leaving WAN cellular/VPN intact.
 */
final class WifiLink {
    private static final String TAG = "iDroidWifi";

    private static final int REPORT_MAGIC = 0x46574449;   // 'IDWF'
    private static final int SCAN_MAGIC = 0x53574449;     // 'IDWS'
    private static final int COMMAND_MAGIC = 0x43574449;  // 'IDWC'

    private static final int REPORT_BYTES = 4 + 112;
    private static final int SCAN_ENTRY_BYTES = 564;
    private static final int MAX_SCAN_RESULTS = 64;
    private static final int MAX_SCAN_IE_BYTES = 512;
    private static final int COMMAND_BYTES = 188;

    private static final int CMD_SET_POWER = 1;
    private static final int CMD_SCAN = 2;
    private static final int CMD_ASSOCIATE = 3;
    private static final int CMD_DISASSOCIATE = 4;
    private static final int ASSOC_ARG_RAW_HEX_PMK = 0x80000000;

    private static final byte SEC_UNKNOWN = 0;
    private static final byte SEC_OPEN = 1;
    private static final byte SEC_WEP = 2;
    private static final byte SEC_WPA2_PSK = 3;
    private static final byte SEC_WPA3_SAE = 4;
    private static final byte SEC_EAP = 5;

    private static final byte[] FALLBACK_SSID = "Android Wi-Fi".getBytes(StandardCharsets.UTF_8);
    private static final byte[] FALLBACK_BSSID = {0x02, (byte) 0xd2, 0x7a, 0x00, 0x00, 0x02};

    private static final class NetEntry {
        Network network;
        NetworkCapabilities caps;
        LinkProperties props;
    }

    private static WifiLink instance;

    private final Context app;
    private final Object lock = new Object();
    private final LinkedHashMap<Network, NetEntry> wifiNetworks = new LinkedHashMap<>();
    private final ArrayDeque<byte[]> txQueue = new ArrayDeque<>();

    private byte[] latestReport;
    private boolean reportDirty;
    private int scanSeqCounter;
    private volatile Network selectedWifiNetwork;

    private String targetSsid = "";
    private boolean targetIsCarPlay;
    private int pendingAssocSeq;
    private int completedAssocSeq;
    private int completedAssocResult;

    private LocalSocket socket;
    private LocalSocket bindListenOwner;
    private LocalServerSocket bindServer;
    private Thread worker;
    private Thread bindWorker;
    private boolean started;
    private int sessionGen;
    private ConnectivityManager.NetworkCallback networkCallback;
    private ConnectivityManager.NetworkCallback specifierCallback;
    private BroadcastReceiver receiver;
    private Object scanResultsCallback;
    private WifiManager.MulticastLock multicastLock;
    private volatile long lastAsyncRefreshMs;

    private WifiLink(Context c) {
        app = c;
    }

    static File socketPath(Context c) {
        return new File(Kernel.home(c), "wifi.sock");
    }

    static File bindSocketPath(Context c) {
        return new File(Kernel.home(c), "wifi-bind.sock");
    }

    static synchronized void start(Context c) {
        if (instance == null) instance = new WifiLink(c.getApplicationContext());
        instance.begin();
    }

    static synchronized void stop() {
        if (instance != null) instance.shutdown();
    }

    /** Nudges the link to re-send when Android's default IPv4 route changes (e.g. VPN or cellular). */
    static void refresh() {
        WifiLink cur;
        synchronized (WifiLink.class) {
            cur = instance;
        }
        if (cur != null) cur.publishIfStarted();
    }

    /**
     * Asynchronously reconciles host Wi-Fi state and scan cache (e.g. on foreground resume),
     * off the UI thread and debounced to avoid redundant work.
     */
    static void refreshAsync() {
        WifiLink cur;
        synchronized (WifiLink.class) {
            cur = instance;
        }
        if (cur == null) return;
        long now = android.os.SystemClock.elapsedRealtime();
        if (now - cur.lastAsyncRefreshMs < 1000L) return;
        cur.lastAsyncRefreshMs = now;
        new Thread(() -> {
            cur.publishIfStarted();
            cur.publishScansIfStarted();
        }, "wifi-host-sync").start();
    }

    /** Connects to an OEM head unit's 5GHz Wireless CarPlay SoftAP while keeping 5G/VPN default WAN. */
    static void connectCarPlaySoftAp(Context c, String ssid, String bssid, String passphrase, boolean isWpa3) {
        start(c);
        WifiLink cur;
        synchronized (WifiLink.class) {
            cur = instance;
        }
        if (cur != null) {
            cur.associateInternal(0, ssid, bssid, passphrase, isWpa3 ? 0x1000 : 0, true);
        }
    }

    private void begin() {
        final int gen;
        synchronized (lock) {
            if (started) return;
            started = true;
            gen = ++sessionGen;
            wifiNetworks.clear();
            txQueue.clear();
            targetSsid = "";
            targetIsCarPlay = false;
            pendingAssocSeq = 0;
            completedAssocSeq = 0;
            completedAssocResult = 0;
        }

        if (HostPrivilege.isAvailable()) {
            HostPrivilege.grantRuntimePermissions(app);
        }

        ConnectivityManager cm = app.getSystemService(ConnectivityManager.class);
        if (cm != null) {
            NetworkRequest req = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                    .build();
            ConnectivityManager.NetworkCallback cb = createNetworkCallback(cm);
            try {
                cm.registerNetworkCallback(req, cb);
                synchronized (lock) {
                    if (sessionGen == gen) networkCallback = cb;
                    else cm.unregisterNetworkCallback(cb);
                }
            } catch (SecurityException ignored) {
            }

            try {
                Network cur = cm.getActiveNetwork();
                if (cur != null) {
                    NetworkCapabilities caps = cm.getNetworkCapabilities(cur);
                    if (caps != null && caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) &&
                            caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)) {
                        LinkProperties props = cm.getLinkProperties(cur);
                        synchronized (lock) {
                            if (sessionGen == gen) {
                                NetEntry e = new NetEntry();
                                e.network = cur;
                                e.caps = caps;
                                e.props = props;
                                wifiNetworks.put(cur, e);
                            }
                        }
                    }
                }
            } catch (SecurityException ignored) {
            }
        }

        BroadcastReceiver r = new BroadcastReceiver() {
            @Override
            public void onReceive(Context context, Intent intent) {
                String action = intent != null ? intent.getAction() : null;
                if (WifiManager.SCAN_RESULTS_AVAILABLE_ACTION.equals(action)) {
                    publishScansIfStarted();
                } else {
                    publishIfStarted();
                }
            }
        };
        IntentFilter filter = new IntentFilter();
        filter.addAction(WifiManager.WIFI_STATE_CHANGED_ACTION);
        filter.addAction(WifiManager.RSSI_CHANGED_ACTION);
        filter.addAction(WifiManager.NETWORK_STATE_CHANGED_ACTION);
        filter.addAction(WifiManager.SCAN_RESULTS_AVAILABLE_ACTION);
        if (Build.VERSION.SDK_INT >= 33)
            app.registerReceiver(r, filter, Context.RECEIVER_NOT_EXPORTED);
        else
            app.registerReceiver(r, filter);

        Object scanCb = null;
        if (Build.VERSION.SDK_INT >= 30) {
            WifiManager wm = app.getSystemService(WifiManager.class);
            if (wm != null) {
                try {
                    WifiManager.ScanResultsCallback cb = new WifiManager.ScanResultsCallback() {
                        @Override
                        public void onScanResultsAvailable() {
                            publishScansIfStarted();
                        }
                    };
                    wm.registerScanResultsCallback(
                            cmd -> new Thread(cmd, "wifi-scan-cb").start(), cb);
                    scanCb = cb;
                } catch (Throwable ignored) {
                }
            }
        }

        Thread t;
        Thread bt;
        synchronized (lock) {
            if (sessionGen != gen) {
                try {
                    app.unregisterReceiver(r);
                } catch (IllegalArgumentException ignored) {
                }
                if (Build.VERSION.SDK_INT >= 30 && scanCb instanceof WifiManager.ScanResultsCallback) {
                    WifiManager wm = app.getSystemService(WifiManager.class);
                    if (wm != null) {
                        try {
                            wm.unregisterScanResultsCallback((WifiManager.ScanResultsCallback) scanCb);
                        } catch (Throwable ignored) {
                        }
                    }
                }
                return;
            }
            receiver = r;
            scanResultsCallback = scanCb;
            t = new Thread(() -> run(gen), "wifi-link");
            bt = new Thread(() -> runBindServer(gen), "wifi-bind-server");
            worker = t;
            bindWorker = bt;
        }

        publish();
        publishScansIfStarted();
        bt.start();
        t.start();
    }

    private void shutdown() {
        ConnectivityManager.NetworkCallback cb;
        ConnectivityManager.NetworkCallback specCb;
        BroadcastReceiver r;
        LocalSocket s;
        LocalServerSocket bss;
        LocalSocket blo;
        Thread t;
        Thread bt;
        synchronized (lock) {
            if (!started) return;
            started = false;
            sessionGen++;
            reportDirty = false;
            txQueue.clear();
            wifiNetworks.clear();
            selectedWifiNetwork = null;
            cb = networkCallback;
            networkCallback = null;
            specCb = specifierCallback;
            specifierCallback = null;
            r = receiver;
            receiver = null;
            Object scb = scanResultsCallback;
            scanResultsCallback = null;
            if (Build.VERSION.SDK_INT >= 30 && scb instanceof WifiManager.ScanResultsCallback) {
                WifiManager wm = app.getSystemService(WifiManager.class);
                if (wm != null) {
                    try {
                        wm.unregisterScanResultsCallback((WifiManager.ScanResultsCallback) scb);
                    } catch (Throwable ignored) {
                    }
                }
            }
            s = socket;
            socket = null;
            bss = bindServer;
            bindServer = null;
            blo = bindListenOwner;
            bindListenOwner = null;
            t = worker;
            worker = null;
            bt = bindWorker;
            bindWorker = null;
            lock.notifyAll();
        }
        ConnectivityManager cm = app.getSystemService(ConnectivityManager.class);
        if (cm != null) {
            if (cb != null) {
                try {
                    cm.unregisterNetworkCallback(cb);
                } catch (IllegalArgumentException ignored) {
                }
            }
            if (specCb != null) {
                try {
                    cm.unregisterNetworkCallback(specCb);
                } catch (IllegalArgumentException ignored) {
                }
            }
        }
        if (r != null) {
            try {
                app.unregisterReceiver(r);
            } catch (IllegalArgumentException ignored) {
            }
        }
        updateMulticastLock(null, false);
        closeQuietly(s);
        if (bss != null) {
            try {
                bss.close();
            } catch (IOException ignored) {
            }
        }
        closeQuietly(blo);
        bindSocketPath(app).delete();
        if (t != null) t.interrupt();
        if (bt != null) bt.interrupt();
    }

    private static void closeQuietly(LocalSocket s) {
        if (s != null) {
            try {
                s.close();
            } catch (IOException ignored) {
            }
        }
    }

    private ConnectivityManager.NetworkCallback createNetworkCallback(ConnectivityManager cm) {
        if (Build.VERSION.SDK_INT >= 31) {
            return new ConnectivityManager.NetworkCallback(
                    ConnectivityManager.NetworkCallback.FLAG_INCLUDE_LOCATION_INFO) {
                @Override
                public void onAvailable(Network network) {
                    onWifiAvailable(cm, network);
                }

                @Override
                public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
                    onWifiCapabilitiesChanged(cm, network, caps);
                }

                @Override
                public void onLinkPropertiesChanged(Network network, LinkProperties props) {
                    onWifiLinkPropertiesChanged(cm, network, props);
                }

                @Override
                public void onLost(Network network) {
                    onWifiLost(network);
                }
            };
        }
        return new ConnectivityManager.NetworkCallback() {
            @Override
            public void onAvailable(Network network) {
                onWifiAvailable(cm, network);
            }

            @Override
            public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
                onWifiCapabilitiesChanged(cm, network, caps);
            }

            @Override
            public void onLinkPropertiesChanged(Network network, LinkProperties props) {
                onWifiLinkPropertiesChanged(cm, network, props);
            }

            @Override
            public void onLost(Network network) {
                onWifiLost(network);
            }
        };
    }

    private void onWifiAvailable(ConnectivityManager cm, Network network) {
        NetworkCapabilities caps = null;
        LinkProperties props = null;
        try {
            caps = cm.getNetworkCapabilities(network);
            props = cm.getLinkProperties(network);
        } catch (SecurityException ignored) {
        }
        synchronized (lock) {
            if (!started) return;
            NetEntry e = wifiNetworks.remove(network);
            if (e == null) e = new NetEntry();
            e.network = network;
            if (caps != null) e.caps = caps;
            if (props != null) e.props = props;
            wifiNetworks.put(network, e);
        }
        publish();
    }

    private void onWifiCapabilitiesChanged(ConnectivityManager cm, Network network, NetworkCapabilities caps) {
        boolean needProps;
        synchronized (lock) {
            if (!started) return;
            NetEntry cur = wifiNetworks.get(network);
            needProps = cur == null || cur.props == null;
        }
        LinkProperties fetchedProps = null;
        if (needProps) {
            try {
                fetchedProps = cm.getLinkProperties(network);
            } catch (SecurityException ignored) {
            }
        }
        synchronized (lock) {
            if (!started) return;
            NetEntry e = wifiNetworks.remove(network);
            if (e == null) e = new NetEntry();
            e.network = network;
            e.caps = caps;
            if (e.props == null && fetchedProps != null) e.props = fetchedProps;
            wifiNetworks.put(network, e);
        }
        publish();
    }

    private void onWifiLinkPropertiesChanged(ConnectivityManager cm, Network network, LinkProperties props) {
        boolean needCaps;
        synchronized (lock) {
            if (!started) return;
            NetEntry cur = wifiNetworks.get(network);
            needCaps = cur == null || cur.caps == null;
        }
        NetworkCapabilities fetchedCaps = null;
        if (needCaps) {
            try {
                fetchedCaps = cm.getNetworkCapabilities(network);
            } catch (SecurityException ignored) {
            }
        }
        synchronized (lock) {
            if (!started) return;
            NetEntry e = wifiNetworks.remove(network);
            if (e == null) e = new NetEntry();
            e.network = network;
            e.props = props;
            if (e.caps == null && fetchedCaps != null) e.caps = fetchedCaps;
            wifiNetworks.put(network, e);
        }
        publish();
    }

    private void onWifiLost(Network network) {
        synchronized (lock) {
            if (!started) return;
            if (wifiNetworks.remove(network) == null) return;
        }
        publish();
    }

    /**
     * Selects the primary Wi-Fi network across single-Wi-Fi and HyperOS Dual-Wi-Fi (wlan0 + wlan2):
     * prefers an explicit guest/CarPlay target SSID and primary wlan0 over secondary wlan2.
     */
    private NetEntry selectActiveWifiLocked(Network active) {
        if (wifiNetworks.isEmpty()) return null;
        String wantSsid = targetSsid;
        boolean hasTarget = wantSsid != null && !wantSsid.isEmpty();

        NetEntry best = null;
        int bestScore = Integer.MIN_VALUE;
        for (Map.Entry<Network, NetEntry> kv : wifiNetworks.entrySet()) {
            NetEntry e = kv.getValue();
            if (e == null || e.caps == null || !e.caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI))
                continue;
            int score = 0;
            String ifn = e.props != null ? e.props.getInterfaceName() : null;
            if ("wlan0".equals(ifn)) score += (hasTarget || targetIsCarPlay) ? 200 : 50;
            else if (ifn != null && ifn.startsWith("wlan")) score += 10;

            String entrySsid = cleanSsid(extractCapsWifiInfo(e.caps));
            if (hasTarget && wantSsid.equals(entrySsid)) {
                score += 1000;
            }
            if (!hasTarget) {
                if (active != null && active.equals(e.network)) score += 120;
                if (e.caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)) score += 80;
            }
            if (e.props != null && !e.props.getLinkAddresses().isEmpty()) score += 20;
            if (score >= bestScore) {
                bestScore = score;
                best = e;
            }
        }
        return best;
    }

    private static WifiInfo extractCapsWifiInfo(NetworkCapabilities caps) {
        if (Build.VERSION.SDK_INT >= 29 && caps != null) {
            TransportInfo ti = caps.getTransportInfo();
            if (ti instanceof WifiInfo) return (WifiInfo) ti;
        }
        return null;
    }

    private static String cleanSsid(WifiInfo info) {
        if (info == null) return "";
        return cleanSsidString(info.getSSID());
    }

    private static String cleanSsidString(String raw) {
        if (raw == null || raw.isEmpty() || "<unknown ssid>".equals(raw)) return "";
        if (raw.length() >= 2 && raw.startsWith("\"") && raw.endsWith("\"")) {
            raw = raw.substring(1, raw.length() - 1);
        }
        return raw;
    }

    private void publishIfStarted() {
        synchronized (lock) {
            if (!started) return;
        }
        publish();
    }

    private void publishScansIfStarted() {
        synchronized (lock) {
            if (!started) return;
        }
        publishScans();
    }

    @SuppressWarnings("deprecation")
    private WifiInfo currentWifiInfo(NetworkCapabilities caps) {
        WifiInfo fromCaps = extractCapsWifiInfo(caps);
        if (fromCaps != null && !cleanSsid(fromCaps).isEmpty()) return fromCaps;
        WifiInfo priv = HostPrivilege.getPrivilegedConnectionInfo();
        if (priv != null && !cleanSsid(priv).isEmpty()) return priv;
        if (fromCaps != null) return fromCaps;
        WifiManager wm = app.getSystemService(WifiManager.class);
        if (wm != null) {
            try {
                return wm.getConnectionInfo();
            } catch (SecurityException ignored) {
            }
        }
        return priv;
    }

    private static byte mapSecurityType(WifiInfo info) {
        if (info == null || Build.VERSION.SDK_INT < 31) return SEC_UNKNOWN;
        switch (info.getCurrentSecurityType()) {
            case WifiInfo.SECURITY_TYPE_OPEN:
            case WifiInfo.SECURITY_TYPE_OWE:
                return SEC_OPEN;
            case WifiInfo.SECURITY_TYPE_WEP:
                return SEC_WEP;
            case WifiInfo.SECURITY_TYPE_PSK:
                return SEC_WPA2_PSK;
            case WifiInfo.SECURITY_TYPE_SAE:
                return SEC_WPA3_SAE;
            case WifiInfo.SECURITY_TYPE_EAP:
            case WifiInfo.SECURITY_TYPE_EAP_WPA3_ENTERPRISE:
            case WifiInfo.SECURITY_TYPE_EAP_WPA3_ENTERPRISE_192_BIT:
            case WifiInfo.SECURITY_TYPE_PASSPOINT_R1_R2:
            case WifiInfo.SECURITY_TYPE_PASSPOINT_R3:
                return SEC_EAP;
            default:
                return SEC_UNKNOWN;
        }
    }

    private static boolean isPureSaeCapabilities(String caps) {
        if (caps == null || caps.isEmpty()) return false;
        String u = caps.toUpperCase(Locale.US);
        boolean hasSae = u.contains("SAE") || u.contains("WPA3");
        boolean hasPsk = u.contains("PSK");
        return hasSae && !hasPsk;
    }

    private static byte mapScanSecurity(String caps) {
        if (caps == null || caps.isEmpty()) return SEC_OPEN;
        String u = caps.toUpperCase(Locale.US);
        if (u.contains("EAP") || u.contains("SUITE-B")) return SEC_EAP;
        if (u.contains("SAE") || u.contains("WPA3")) return SEC_WPA3_SAE;
        if (u.contains("PSK") || u.contains("WPA2") || u.contains("WPA")) return SEC_WPA2_PSK;
        if (u.contains("WEP")) return SEC_WEP;
        return SEC_OPEN;
    }

    private void updateMulticastLock(WifiManager wm, boolean wantHeld) {
        synchronized (lock) {
            if (wantHeld) {
                if (multicastLock == null && wm != null) {
                    try {
                        WifiManager.MulticastLock ml = wm.createMulticastLock("idroid-mdns");
                        if (ml != null) {
                            ml.setReferenceCounted(false);
                            multicastLock = ml;
                        }
                    } catch (Throwable ignored) {
                    }
                }
                if (multicastLock != null && !multicastLock.isHeld()) {
                    try {
                        multicastLock.acquire();
                    } catch (Throwable ignored) {
                    }
                }
            } else if (multicastLock != null && multicastLock.isHeld()) {
                try {
                    multicastLock.release();
                } catch (Throwable ignored) {
                }
            }
        }
    }

    private static byte[] validHwMac(byte[] raw) {
        if (raw == null || raw.length != 6) return null;
        boolean allZero = true;
        for (byte b : raw) {
            if (b != 0) {
                allZero = false;
                break;
            }
        }
        if (allZero) return null;
        if (raw[0] == 0x02 && raw[1] == 0 && raw[2] == 0 && raw[3] == 0 && raw[4] == 0 && raw[5] == 0) {
            return null;
        }
        return raw;
    }

    private void publish() {
        ConnectivityManager cm = app.getSystemService(ConnectivityManager.class);
        WifiManager wm = app.getSystemService(WifiManager.class);
        boolean powered = false;
        if (wm != null) {
            try {
                powered = wm.isWifiEnabled();
            } catch (SecurityException ignored) {
            }
        }
        Network active = null;
        if (cm != null) {
            try {
                active = cm.getActiveNetwork();
            } catch (SecurityException ignored) {
            }
        }
        NetworkCapabilities caps = null;
        LinkProperties props = null;
        Network chosenNet = null;
        int assocResult;
        int assocSeq;
        String wantSsid;
        int pendSeq;
        synchronized (lock) {
            if (!started) return;
            NetEntry chosen = selectActiveWifiLocked(active);
            if (chosen != null) {
                chosenNet = chosen.network;
                caps = chosen.caps;
                props = chosen.props;
            }
            selectedWifiNetwork = chosenNet;
            wantSsid = targetSsid;
            pendSeq = pendingAssocSeq;
            assocResult = completedAssocResult;
            assocSeq = completedAssocSeq;
        }

        boolean associated = caps != null && caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI);
        if (associated) powered = true;
        updateMulticastLock(wm, associated);

        int rssi = -52;
        int freq = 5180;
        int speed = 866;
        byte security = SEC_UNKNOWN;
        byte[] ssidBytes = FALLBACK_SSID;
        byte[] bssidBytes = FALLBACK_BSSID;
        byte[] hwMac = null;
        String liveSsid = "";

        WifiInfo info = currentWifiInfo(caps);
        if (info != null) {
            int r = info.getRssi();
            if (r > -120 && r < 0) rssi = r;
            int f = info.getFrequency();
            if (f >= 2400 && f <= 7200) freq = f;
            int s = Build.VERSION.SDK_INT >= 29 ? info.getTxLinkSpeedMbps() : info.getLinkSpeed();
            if (s <= 0) s = info.getLinkSpeed();
            if (s > 0) speed = s;
            security = mapSecurityType(info);
            liveSsid = cleanSsid(info);
            if (!liveSsid.isEmpty()) {
                byte[] utf8 = liveSsid.getBytes(StandardCharsets.UTF_8);
                if (utf8.length <= 32) ssidBytes = utf8;
            }
            byte[] parsedBssid = parseMac(info.getBSSID());
            if (parsedBssid != null) bssidBytes = parsedBssid;
            try {
                hwMac = parseMac(info.getMacAddress());
            } catch (SecurityException ignored) {
            }
        }

        if (associated && pendSeq != 0 && (wantSsid.isEmpty() || wantSsid.equals(liveSsid))) {
            synchronized (lock) {
                if (pendingAssocSeq == pendSeq) {
                    pendingAssocSeq = 0;
                    completedAssocSeq = pendSeq;
                    completedAssocResult = 1;
                    assocSeq = pendSeq;
                    assocResult = 1;
                }
            }
        } else if (associated && assocResult == 0) {
            assocResult = 1;
        }

        byte[] ip4 = new byte[4];
        byte[] mask4 = new byte[4];
        byte[] gw4 = new byte[4];
        byte[] ip6ll = new byte[16];
        byte hasIp6Ll = 0;
        int hostIfIndex = 0;

        if (associated && props != null) {
            String ifName = props.getInterfaceName();
            if (ifName != null && !ifName.isEmpty()) {
                try {
                    NetworkInterface nif = NetworkInterface.getByName(ifName);
                    if (nif != null) {
                        hostIfIndex = nif.getIndex();
                        if (hwMac == null) hwMac = validHwMac(nif.getHardwareAddress());
                    }
                } catch (Exception ignored) {
                }
            }
            for (LinkAddress la : props.getLinkAddresses()) {
                InetAddress addr = la.getAddress();
                if (addr instanceof Inet4Address && !addr.isLoopbackAddress() && ip4[0] == 0) {
                    ip4 = addr.getAddress();
                    int prefix = Math.max(0, Math.min(32, la.getPrefixLength()));
                    int m = prefix == 0 ? 0 : (int) (0xffffffffL << (32 - prefix));
                    mask4[0] = (byte) ((m >>> 24) & 0xff);
                    mask4[1] = (byte) ((m >>> 16) & 0xff);
                    mask4[2] = (byte) ((m >>> 8) & 0xff);
                    mask4[3] = (byte) (m & 0xff);
                } else if (addr instanceof Inet6Address && addr.isLinkLocalAddress() && hasIp6Ll == 0) {
                    byte[] raw6 = addr.getAddress();
                    if (raw6 != null && raw6.length == 16) {
                        System.arraycopy(raw6, 0, ip6ll, 0, 16);
                        hasIp6Ll = 1;
                    }
                }
            }
            for (RouteInfo ri : props.getRoutes()) {
                InetAddress gw = ri.getGateway();
                if (ri.isDefaultRoute() && gw instanceof Inet4Address) {
                    gw4 = gw.getAddress();
                    break;
                }
            }
        }

        ByteBuffer b = ByteBuffer.allocate(REPORT_BYTES).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(REPORT_MAGIC);
        b.putInt(powered ? 1 : 0);
        b.putInt(associated ? 1 : 0);
        b.putInt(rssi);
        b.putInt(freq);
        b.putInt(speed);
        b.put(ip4);
        b.put(mask4);
        b.put(gw4);
        int slen = associated ? Math.min(ssidBytes.length, 32) : 0;
        b.putInt(slen);
        byte[] ssidField = new byte[32];
        if (slen > 0) System.arraycopy(ssidBytes, 0, ssidField, 0, slen);
        b.put(ssidField);
        b.put(bssidBytes, 0, 6);
        b.put(associated ? security : SEC_UNKNOWN);
        b.put(associated ? hasIp6Ll : (byte) 0);
        b.put(ip6ll);
        b.putInt(associated ? hostIfIndex : 0);
        b.putInt(assocResult);
        b.putInt(assocSeq);
        b.put((byte) (hwMac != null ? 1 : 0));
        b.put(hwMac != null ? hwMac : new byte[6], 0, 6);
        b.put((byte) 0);

        byte[] next = b.array();
        synchronized (lock) {
            if (!started) return;
            if (latestReport != null && java.util.Arrays.equals(latestReport, next)) return;
            latestReport = next;
            reportDirty = true;
            lock.notifyAll();
        }
    }

    @SuppressWarnings("deprecation")
    private List<ScanResult> getScanResultsSafe(WifiManager wm) {
        List<ScanResult> priv = HostPrivilege.getPrivilegedWifiScanResults();
        if (priv != null) return priv;
        if (wm == null) return Collections.emptyList();
        if (app.checkSelfPermission(android.Manifest.permission.ACCESS_FINE_LOCATION)
                != android.content.pm.PackageManager.PERMISSION_GRANTED
                && app.checkSelfPermission(android.Manifest.permission.ACCESS_COARSE_LOCATION)
                != android.content.pm.PackageManager.PERMISSION_GRANTED) {
            return Collections.emptyList();
        }
        try {
            List<ScanResult> raw = wm.getScanResults();
            return raw != null ? raw : Collections.emptyList();
        } catch (SecurityException e) {
            return Collections.emptyList();
        }
    }

    @SuppressWarnings("deprecation")
    private void publishScans() {
        WifiManager wm = app.getSystemService(WifiManager.class);
        if (wm == null) return;
        List<ScanResult> raw = getScanResultsSafe(wm);

        List<ScanResult> sorted = new ArrayList<>(raw);
        Collections.sort(sorted, new Comparator<ScanResult>() {
            @Override
            public int compare(ScanResult a, ScanResult b) {
                return Integer.compare(b.level, a.level);
            }
        });

        LinkedHashMap<String, ScanResult> dedup = new LinkedHashMap<>();
        for (ScanResult sr : sorted) {
            if (sr == null) continue;
            String ssid = cleanSsidString(sr.SSID);
            if (ssid.isEmpty()) continue;
            byte[] utf8 = ssid.getBytes(StandardCharsets.UTF_8);
            if (utf8.length == 0 || utf8.length > 32) continue;
            String key = (sr.BSSID != null && !sr.BSSID.isEmpty()) ? sr.BSSID : ssid;
            if (!dedup.containsKey(key)) {
                dedup.put(key, sr);
                if (dedup.size() >= MAX_SCAN_RESULTS) break;
            }
        }

        int seq;
        synchronized (lock) {
            if (!started) return;
            seq = ++scanSeqCounter;
        }

        int count = dedup.size();
        ByteBuffer pkt = ByteBuffer.allocate(12 + count * SCAN_ENTRY_BYTES).order(ByteOrder.LITTLE_ENDIAN);
        pkt.putInt(SCAN_MAGIC);
        pkt.putInt(seq);
        pkt.putInt(count);

        for (ScanResult sr : dedup.values()) {
            String ssid = cleanSsidString(sr.SSID);
            byte[] ssidUtf8 = ssid.getBytes(StandardCharsets.UTF_8);
            int slen = Math.min(ssidUtf8.length, 32);
            byte sec = mapScanSecurity(sr.capabilities);
            short capBits = (short) (sec >= SEC_WEP ? 0x0431 : 0x0421);
            byte[] bssid = parseMac(sr.BSSID);
            if (bssid == null) bssid = FALLBACK_BSSID;

            byte[] ieBuf = new byte[MAX_SCAN_IE_BYTES];
            int ieLen = encodeInformationElements(sr, ieBuf);

            pkt.putInt(sr.level);
            pkt.putInt(sr.frequency > 0 ? sr.frequency : 2412);
            pkt.putShort(capBits);
            pkt.put(sec);
            pkt.put((byte) slen);
            byte[] ssidField = new byte[32];
            System.arraycopy(ssidUtf8, 0, ssidField, 0, slen);
            pkt.put(ssidField);
            pkt.put(bssid, 0, 6);
            pkt.putShort((short) ieLen);
            pkt.put(ieBuf);
        }

        byte[] bytes = pkt.array();
        synchronized (lock) {
            if (!started) return;
            while (txQueue.size() >= 4) txQueue.pollFirst();
            txQueue.addLast(bytes);
            lock.notifyAll();
        }
    }

    private static int encodeInformationElements(ScanResult sr, byte[] dst) {
        if (Build.VERSION.SDK_INT < 30 || sr == null) return 0;
        List<ScanResult.InformationElement> ies;
        try {
            ies = sr.getInformationElements();
        } catch (Throwable ignored) {
            return 0;
        }
        if (ies == null || ies.isEmpty()) return 0;

        int pos = 0;
        for (ScanResult.InformationElement ie : ies) {
            if (ie == null) continue;
            ByteBuffer bb = ie.getBytes();
            if (bb == null) continue;
            ByteBuffer dup = bb.duplicate();
            int len = dup.remaining();
            int id = ie.getId() & 0xff;
            if (id == 255) {
                int idExt = ie.getIdExt() & 0xff;
                boolean needExtByte = idExt != 0 && (len == 0 || ((dup.get(dup.position()) & 0xff) != idExt));
                int totalPayload = len + (needExtByte ? 1 : 0);
                if (totalPayload <= 0 || totalPayload > 255 || pos + 2 + totalPayload > dst.length) continue;
                dst[pos++] = (byte) 255;
                dst[pos++] = (byte) totalPayload;
                if (needExtByte) dst[pos++] = (byte) idExt;
                dup.get(dst, pos, len);
                pos += len;
            } else {
                if (len < 0 || len > 255 || pos + 2 + len > dst.length) continue;
                dst[pos++] = (byte) id;
                dst[pos++] = (byte) len;
                if (len > 0) {
                    dup.get(dst, pos, len);
                    pos += len;
                }
            }
        }
        return pos;
    }

    private static byte[] parseMac(String s) {
        if (s == null || "02:00:00:00:00:00".equals(s) || "00:00:00:00:00:00".equals(s)) return null;
        String[] parts = s.split(":");
        if (parts.length != 6) return null;
        byte[] out = new byte[6];
        try {
            for (int i = 0; i < 6; i++) out[i] = (byte) Integer.parseInt(parts[i], 16);
        } catch (NumberFormatException e) {
            return null;
        }
        return out;
    }

    private static String formatMac(byte[] b) {
        if (b == null || b.length < 6) return null;
        boolean any = false;
        for (int i = 0; i < 6; i++) {
            if (b[i] != 0) {
                any = true;
                break;
            }
        }
        if (!any) return null;
        return String.format(Locale.US, "%02X:%02X:%02X:%02X:%02X:%02X",
                b[0] & 0xff, b[1] & 0xff, b[2] & 0xff, b[3] & 0xff, b[4] & 0xff, b[5] & 0xff);
    }

    private void handleCommand(byte[] raw) {
        ByteBuffer b = ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN);
        int magic = b.getInt();
        if (magic != COMMAND_MAGIC) return;
        int seq = b.getInt();
        int op = b.getInt();
        int arg = b.getInt();
        int ssidLen = Math.max(0, Math.min(32, b.getInt()));
        byte[] ssidArr = new byte[32];
        b.get(ssidArr);
        byte[] bssidArr = new byte[6];
        b.get(bssidArr);
        int pskLen = Math.max(0, Math.min(128, b.getShort() & 0xffff));
        byte[] pskArr = new byte[128];
        b.get(pskArr);

        switch (op) {
            case CMD_SET_POWER: {
                boolean wantOn = arg != 0;
                boolean ok = HostPrivilege.setWifiEnabled(wantOn);
                if (!ok && Build.VERSION.SDK_INT >= 29) {
                    try {
                        Intent panel = new Intent(Settings.Panel.ACTION_WIFI);
                        panel.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                        app.startActivity(panel);
                    } catch (Throwable ignored) {
                    }
                }
                publishIfStarted();
                break;
            }
            case CMD_SCAN: {
                boolean startedScan = HostPrivilege.startWifiScan();
                if (!startedScan) {
                    WifiManager wm = app.getSystemService(WifiManager.class);
                    if (wm != null) {
                        try {
                            startedScan = wm.startScan();
                        } catch (Throwable ignored) {
                        }
                    }
                }
                // Publish current scan cache immediately so throttled requests never stall wifid;
                // SCAN_RESULTS_AVAILABLE_ACTION will push fresh results when the radio sweep completes.
                publishScansIfStarted();
                if (!startedScan) {
                    Log.d(TAG, "Wi-Fi scan throttled or cached; served latest scan table");
                }
                break;
            }
            case CMD_ASSOCIATE: {
                String ssid = ssidLen > 0 ? new String(ssidArr, 0, ssidLen, StandardCharsets.UTF_8) : "";
                String bssid = formatMac(bssidArr);
                boolean rawHexPmk = (arg & ASSOC_ARG_RAW_HEX_PMK) != 0;
                String psk = pskLen > 0
                        ? new String(pskArr, 0, pskLen, rawHexPmk ? StandardCharsets.US_ASCII : StandardCharsets.UTF_8)
                        : "";
                associateInternal(seq, ssid, bssid, psk, arg, false);
                break;
            }
            case CMD_DISASSOCIATE: {
                clearSpecifierRequest();
                synchronized (lock) {
                    targetSsid = "";
                    targetIsCarPlay = false;
                    pendingAssocSeq = 0;
                }
                HostPrivilege.disconnectWifi(app);
                publishIfStarted();
                break;
            }
            default:
                break;
        }
    }

    private void clearSpecifierRequest() {
        ConnectivityManager.NetworkCallback oldCb;
        synchronized (lock) {
            oldCb = specifierCallback;
            specifierCallback = null;
        }
        if (oldCb != null) {
            ConnectivityManager cm = app.getSystemService(ConnectivityManager.class);
            if (cm != null) {
                try {
                    cm.unregisterNetworkCallback(oldCb);
                } catch (IllegalArgumentException ignored) {
                }
            }
        }
    }

    @SuppressWarnings("deprecation")
    private void associateInternal(int cmdSeq, String ssid, String bssid, String psk,
                                   int authUpper, boolean forCarPlay) {
        if (ssid == null || ssid.isEmpty()) return;
        HostBluetooth.cancelDiscoveryIfActive();
        final boolean rawHexPmk = (authUpper & ASSOC_ARG_RAW_HEX_PMK) != 0;
        final int cleanAuthUpper = authUpper & ~ASSOC_ARG_RAW_HEX_PMK;
        final String explicitBssid = (bssid != null && !bssid.isEmpty() && !"00:00:00:00:00:00".equals(bssid))
                ? bssid : null;
        ScanResult best = null;
        WifiManager wm = app.getSystemService(WifiManager.class);
        if (wm != null) {
            try {
                List<ScanResult> scans = getScanResultsSafe(wm);
                if (!scans.isEmpty()) {
                    for (ScanResult sr : scans) {
                        if (sr == null || !ssid.equals(cleanSsidString(sr.SSID))) continue;
                        if (explicitBssid != null && sr.BSSID != null
                                && explicitBssid.equalsIgnoreCase(sr.BSSID)) {
                            best = sr;
                            break;
                        }
                        if (best == null) {
                            best = sr;
                        } else {
                            boolean sr5g = sr.frequency >= 4900;
                            boolean best5g = best.frequency >= 4900;
                            if ((sr5g && !best5g) || (sr5g == best5g && sr.level > best.level)) {
                                best = sr;
                            }
                        }
                    }
                }
            } catch (SecurityException ignored) {
            }
        }
        final boolean seenInScan = (best != null);
        // Apple's APPLE80211_AUTHTYPE_UPPER bit 64 (0x40) is WPA2_PSK_SHA256 (802.11w PMF), NOT WPA3-SAE!
        // Only select pure SAE when the AP advertises SAE without PSK (no WPA2/WPA3 transition) or when
        // hidden and authUpper explicitly requests SAE (0x1000 / 0x10000) without WPA/WPA2 PSK (0x18).
        final boolean pureSae = !rawHexPmk && (seenInScan
                ? isPureSaeCapabilities(best.capabilities)
                : ((cleanAuthUpper & 0x11000) != 0 && (cleanAuthUpper & 0x18) == 0));
        final boolean hidden = !seenInScan;
        final boolean allowAutojoin = !forCarPlay;

        clearSpecifierRequest();
        synchronized (lock) {
            targetSsid = ssid;
            targetIsCarPlay = forCarPlay;
            if (cmdSeq != 0) {
                pendingAssocSeq = cmdSeq;
                completedAssocResult = 0;
            }
        }

        if (!HostPrivilege.isAvailable()) {
            HostPrivilege.maybeAutoRequestShizuku();
        }

        if (HostPrivilege.isAvailable()) {
            HostPrivilege.setWifiEnabled(true);
            boolean dispatched = HostPrivilege.connectWifiPrimaryAsync(
                    ssid, psk, rawHexPmk, pureSae, hidden, allowAutojoin,
                    new HostPrivilege.ConnectCallback() {
                        @Override
                        public void onAccepted() {
                            if (forCarPlay) {
                                WifiInfo wi = HostPrivilege.getPrivilegedConnectionInfo();
                                if (wi != null && wi.getNetworkId() >= 0) {
                                    HostPrivilege.disableWifiAutojoin(wi.getNetworkId());
                                }
                            }
                            publishIfStarted();
                        }

                        @Override
                        public void onFailure(int reason) {
                            Log.w(TAG, "Privileged Wi-Fi connect failed reason=" + reason);
                            if (rawHexPmk || !requestSpecifierFallback(cmdSeq, ssid, explicitBssid, psk, pureSae)) {
                                markAssocFailed(cmdSeq);
                            }
                        }
                    });
            if (dispatched) return;
        }

        if (rawHexPmk || !requestSpecifierFallback(cmdSeq, ssid, explicitBssid, psk, pureSae)) {
            markAssocFailed(cmdSeq);
        }
    }

    private boolean requestSpecifierFallback(int cmdSeq, String ssid, String explicitBssid,
                                             String psk, boolean pureSae) {
        if (Build.VERSION.SDK_INT < 29) return false;
        ConnectivityManager cm = app.getSystemService(ConnectivityManager.class);
        if (cm == null) return false;
        try {
            WifiNetworkSpecifier.Builder sb = new WifiNetworkSpecifier.Builder().setSsid(ssid);
            if (explicitBssid != null && !explicitBssid.isEmpty()) {
                sb.setBssid(MacAddress.fromString(explicitBssid));
            }
            if (psk != null && !psk.isEmpty()) {
                if (pureSae) sb.setWpa3Passphrase(psk);
                else sb.setWpa2Passphrase(psk);
            }
            NetworkRequest nr = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                    .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                    .setNetworkSpecifier(sb.build())
                    .build();
            ConnectivityManager.NetworkCallback cb = new ConnectivityManager.NetworkCallback() {
                @Override
                public void onAvailable(Network network) {
                    onWifiAvailable(cm, network);
                }

                @Override
                public void onUnavailable() {
                    markAssocFailed(cmdSeq);
                }

                @Override
                public void onLost(Network network) {
                    onWifiLost(network);
                }
            };
            synchronized (lock) {
                specifierCallback = cb;
            }
            cm.requestNetwork(nr, cb);
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "WifiNetworkSpecifier fallback failed", t);
            return false;
        }
    }

    private void markAssocFailed(int cmdSeq) {
        if (cmdSeq == 0) return;
        synchronized (lock) {
            if (pendingAssocSeq == cmdSeq) {
                pendingAssocSeq = 0;
                completedAssocSeq = cmdSeq;
                completedAssocResult = 2;
            }
        }
        publishIfStarted();
    }

    private void run(int gen) {
        while (true) {
            byte[] packet = null;
            LocalSocket s;
            synchronized (lock) {
                while (started && sessionGen == gen && !reportDirty && txQueue.isEmpty()) {
                    try {
                        lock.wait();
                    } catch (InterruptedException e) {
                        return;
                    }
                }
                if (!started || sessionGen != gen) return;
                if (reportDirty) {
                    packet = latestReport;
                    reportDirty = false;
                } else if (!txQueue.isEmpty()) {
                    packet = txQueue.pollFirst();
                }
                s = socket;
            }
            if (packet == null) continue;
            try {
                if (s == null) s = connect(gen);
                if (s == null) return;
                OutputStream out = s.getOutputStream();
                out.write(packet);
                out.flush();
            } catch (IOException e) {
                lost(s, gen);
                synchronized (lock) {
                    if (!started || sessionGen != gen) return;
                    try {
                        lock.wait(500);
                    } catch (InterruptedException x) {
                        return;
                    }
                }
            }
        }
    }

    private LocalSocket connect(int gen) throws IOException {
        LocalSocket s = new LocalSocket();
        try {
            s.connect(new LocalSocketAddress(socketPath(app).getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            if (s.getPeerCredentials().getUid() != android.os.Process.myUid())
                throw new IOException("unexpected wifi socket peer");
        } catch (IOException e) {
            s.close();
            throw e;
        }
        synchronized (lock) {
            if (!started || sessionGen != gen) {
                closeQuietly(s);
                return null;
            }
            socket = s;
            reportDirty = true;
        }
        new Thread(() -> readCommandsLoop(s, gen), "wifi-link-rx").start();
        publishScansIfStarted();
        return s;
    }

    private void readCommandsLoop(LocalSocket s, int gen) {
        byte[] cmdBuf = new byte[COMMAND_BYTES];
        try {
            InputStream in = s.getInputStream();
            while (started && sessionGen == gen) {
                readFully(in, cmdBuf, COMMAND_BYTES);
                handleCommand(cmdBuf);
            }
        } catch (IOException ignored) {
        }
        lost(s, gen);
    }

    private static void readFully(InputStream in, byte[] dst, int len) throws IOException {
        int off = 0;
        while (off < len) {
            int n = in.read(dst, off, len - off);
            if (n < 0) throw new EOFException();
            off += n;
        }
    }

    private void lost(LocalSocket s, int gen) {
        synchronized (lock) {
            if (socket != s) return;
            socket = null;
            if (started && sessionGen == gen) {
                reportDirty = true;
                lock.notifyAll();
            }
        }
        closeQuietly(s);
    }

    /**
     * Private Unix stream server (<home>/wifi-bind.sock) receiving guest TCP/UDP socket fds via
     * SCM_RIGHTS and binding them to the active Wi-Fi Network via official Network.bindSocket(fd).
     */
    private void runBindServer(int gen) {
        File path = bindSocketPath(app);
        path.delete();
        LocalSocket owner = new LocalSocket(LocalSocket.SOCKET_STREAM);
        LocalServerSocket server;
        try {
            owner.bind(new LocalSocketAddress(path.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            Os.listen(owner.getFileDescriptor(), 32);
            server = new LocalServerSocket(owner.getFileDescriptor());
        } catch (Exception e) {
            Log.w(TAG, "Cannot bind wifi-bind.sock", e);
            closeQuietly(owner);
            return;
        }

        synchronized (lock) {
            if (!started || sessionGen != gen) {
                try {
                    server.close();
                } catch (IOException ignored) {
                }
                closeQuietly(owner);
                path.delete();
                return;
            }
            bindListenOwner = owner;
            bindServer = server;
        }

        final int myUid = android.os.Process.myUid();
        while (true) {
            synchronized (lock) {
                if (!started || sessionGen != gen) break;
            }
            LocalSocket client;
            try {
                client = server.accept();
            } catch (IOException e) {
                break;
            }
            if (client == null) continue;
            try {
                if (client.getPeerCredentials().getUid() == myUid) {
                    int b = client.getInputStream().read();
                    byte status = 1;
                    if (b >= 0) {
                        FileDescriptor[] fds = client.getAncillaryFileDescriptors();
                        Network net = selectedWifiNetwork;
                        if (fds != null && fds.length > 0) {
                            boolean allBound = net != null;
                            for (FileDescriptor fd : fds) {
                                if (fd == null) continue;
                                try {
                                    if (net != null) net.bindSocket(fd);
                                } catch (Exception bindErr) {
                                    allBound = false;
                                } finally {
                                    try {
                                        Os.close(fd);
                                    } catch (Exception ignored) {
                                    }
                                }
                            }
                            if (allBound) status = 0;
                        }
                    }
                    OutputStream out = client.getOutputStream();
                    out.write(status);
                    out.flush();
                }
            } catch (IOException ignored) {
            } finally {
                closeQuietly(client);
            }
        }
    }
}
