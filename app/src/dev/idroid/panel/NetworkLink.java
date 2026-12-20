// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.RouteInfo;
import android.os.Build;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileDescriptor;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.nio.channels.FileChannel;
import java.nio.channels.FileLock;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

/**
 * Publishes active IPv4 prefixes, next-hop gateways, and DNS servers for ikernel's dual-NIC
 * routing (en0 = Wi-Fi / CarPlay LAN, en1 = non-Wi-Fi WAN), and provides an SCM_RIGHTS
 * socket-binding server (<home>/net-bind.sock) so en1 traffic binds to a validated VPN
 * (not riding on unvalidated CarPlay Wi-Fi) or a validated non-Wi-Fi network (cellular,
 * Ethernet, etc.) via Network.bindSocket(). en1 is never bound to TRANSPORT_WIFI.
 */
final class NetworkLink extends ConnectivityManager.NetworkCallback {
    private static NetworkLink current;
    private final ConnectivityManager cm;
    private final File home;
    private final File file;
    private final File lockFile;
    private final File wifiIfIndexFile;
    private final File netHandlesFile;
    private final boolean dualNic;
    private RandomAccessFile lockRaf;
    private FileLock publisherLock;

    private Network defaultNetwork;
    private volatile boolean suppressDns;
    private Network wifiNetwork;
    private boolean wifiValidated;
    private final LinkedHashMap<Network, Boolean> wifiCandidates = new LinkedHashMap<>();
    private Network cellularNetwork;
    private boolean cellularRequested;
    private final LinkedHashSet<Network> nonWifiNetworks = new LinkedHashSet<>();
    private final LinkedHashSet<Network> validatedNonWifiNetworks = new LinkedHashSet<>();
    private final LinkedHashSet<Network> vpnNetworks = new LinkedHashSet<>();
    private final LinkedHashSet<Network> validatedVpnNetworks = new LinkedHashSet<>();
    private final LinkedHashSet<Network> vpnOnUnvalidatedWifi = new LinkedHashSet<>();
    private final HashMap<Network, NetworkCapabilities> capabilities = new HashMap<>();

    private LocalSocket bindListeningSocket;
    private LocalServerSocket bindServer;
    private Thread bindThread;

    // Shared deterministic Wi-Fi candidate selector used by both NetworkLink and WifiLink.
    // Tie-breaking is independent of callback insertion/reinsertion order.
    static <T> T selectWifiCandidate(Map<T, Boolean> candidates, T active) {
        return selectWifiCandidate(candidates, active,
                (a, b) -> String.valueOf(a).compareTo(String.valueOf(b)));
    }

    static <T> T selectWifiCandidate(Map<T, Boolean> candidates, T active,
                                     java.util.Comparator<T> tieBreaker) {
        if (candidates == null || candidates.isEmpty()) return null;
        if (active != null && candidates.containsKey(active)) return active;
        T bestValidated = null;
        T bestFallback = null;
        for (Map.Entry<T, Boolean> e : candidates.entrySet()) {
            T key = e.getKey();
            if (Boolean.TRUE.equals(e.getValue())) {
                if (bestValidated == null || tieBreaker.compare(key, bestValidated) > 0) {
                    bestValidated = key;
                }
            } else {
                if (bestFallback == null || tieBreaker.compare(key, bestFallback) > 0) {
                    bestFallback = key;
                }
            }
        }
        return bestValidated != null ? bestValidated : bestFallback;
    }

    static boolean isUsableWifi(boolean hasWifiTransport, boolean isLocalNetwork) {
        return hasWifiTransport && !isLocalNetwork;
    }

    static boolean isUsableWifi(NetworkCapabilities caps) {
        if (caps == null) return false;
        boolean local = Build.VERSION.SDK_INT >= 35
                && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_LOCAL_NETWORK);
        return isUsableWifi(caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI), local);
    }

    static Network selectWifiNetwork(Map<Network, Boolean> candidates, Network active) {
        return selectWifiCandidate(candidates, active, (a, b) -> {
            long ha = 0L, hb = 0L;
            try { ha = a.getNetworkHandle(); } catch (RuntimeException ignored) { }
            try { hb = b.getNetworkHandle(); } catch (RuntimeException ignored) { }
            return Long.compare(ha, hb);
        });
    }

    private void recomputeWifiSelectionLocked() {
        Network selected = selectWifiNetwork(wifiCandidates, activeDefaultNetworkLocked());
        wifiNetwork = selected;
        wifiValidated = selected != null && Boolean.TRUE.equals(wifiCandidates.get(selected));
    }

    private final ConnectivityManager.NetworkCallback wifiCallback = new ConnectivityManager.NetworkCallback() {
        @Override public void onAvailable(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                NetworkCapabilities caps = null;
                try { caps = cm.getNetworkCapabilities(network); } catch (RuntimeException ignored) { }
                if (!isUsableWifi(caps)) {
                    if (wifiCandidates.remove(network) == null) return;
                    recomputeWifiSelectionLocked();
                    reevaluateVpnUnderlaysLocked();
                    syncCellularRequest();
                    refreshAll();
                    return;
                }
                boolean validated = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED);
                wifiCandidates.put(network, validated);
                recomputeWifiSelectionLocked();
                reevaluateVpnUnderlaysLocked();
                syncCellularRequest();
                refreshAll();
            }
        }

        @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                if (!isUsableWifi(caps)) {
                    if (wifiCandidates.remove(network) == null) return;
                    recomputeWifiSelectionLocked();
                    reevaluateVpnUnderlaysLocked();
                    syncCellularRequest();
                    refreshAll();
                    return;
                }
                boolean validated = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED);
                Boolean prev = wifiCandidates.put(network, validated);
                Network prevSelected = wifiNetwork;
                boolean prevValidated = wifiValidated;
                recomputeWifiSelectionLocked();
                if (prev != null && prev == validated
                        && (prevSelected == null ? wifiNetwork == null : prevSelected.equals(wifiNetwork))
                        && prevValidated == wifiValidated) {
                    return;
                }
                reevaluateVpnUnderlaysLocked();
                syncCellularRequest();
                refreshAll();
            }
        }

        @Override public void onLinkPropertiesChanged(Network network, LinkProperties properties) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                if (!wifiCandidates.containsKey(network)) {
                    NetworkCapabilities caps = null;
                    try { caps = cm.getNetworkCapabilities(network); } catch (RuntimeException ignored) { }
                    if (!isUsableWifi(caps)) return;
                    boolean validated = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED);
                    wifiCandidates.put(network, validated);
                }
                recomputeWifiSelectionLocked();
                refreshAll();
            }
        }

        @Override public void onLost(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                if (wifiCandidates.remove(network) != null) {
                    recomputeWifiSelectionLocked();
                    reevaluateVpnUnderlaysLocked();
                    syncCellularRequest();
                    refreshAll();
                }
            }
        }
    };

    private final ConnectivityManager.NetworkCallback validatedCallback = new ConnectivityManager.NetworkCallback() {
        @Override public void onAvailable(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                updateValidatedNetworkLocked(network, null);
                refreshAll();
            }
        }

        @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                updateValidatedNetworkLocked(network, caps);
                refreshAll();
            }
        }

        @Override public void onLinkPropertiesChanged(Network network, LinkProperties properties) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                updateValidatedNetworkLocked(network, null);
                refreshAll();
            }
        }

        @Override public void onLost(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                boolean changed = nonWifiNetworks.remove(network);
                changed |= validatedNonWifiNetworks.remove(network);
                changed |= validatedVpnNetworks.remove(network);
                changed |= vpnOnUnvalidatedWifi.remove(network);
                if (changed) refreshAll();
            }
        }
    };

    private final ConnectivityManager.NetworkCallback cellularCallback = new ConnectivityManager.NetworkCallback() {
        @Override public void onAvailable(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                cellularNetwork = network;
                updateValidatedNetworkLocked(network, null);
                refreshAll();
            }
        }

        @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                cellularNetwork = network;
                updateValidatedNetworkLocked(network, caps);
                refreshAll();
            }
        }

        @Override public void onLinkPropertiesChanged(Network network, LinkProperties properties) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                cellularNetwork = network;
                refreshAll();
            }
        }

        @Override public void onLost(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                if (network.equals(cellularNetwork)) cellularNetwork = null;
                validatedNonWifiNetworks.remove(network);
                nonWifiNetworks.remove(network);
                refreshAll();
            }
        }
    };

    private final ConnectivityManager.NetworkCallback vpnCallback = new ConnectivityManager.NetworkCallback() {
        @Override public void onAvailable(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                vpnNetworks.add(network);
                updateVpnStatusLocked(network, null);
                refreshAll();
            }
        }

        @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                vpnNetworks.add(network);
                capabilities.put(network, caps);
                updateVpnStatusLocked(network, caps);
                refreshAll();
            }
        }

        @Override public void onLinkPropertiesChanged(Network network, LinkProperties properties) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                vpnNetworks.add(network);
                updateVpnStatusLocked(network, null);
                refreshAll();
            }
        }

        @Override public void onLost(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                vpnNetworks.remove(network);
                capabilities.remove(network);
                validatedVpnNetworks.remove(network);
                vpnOnUnvalidatedWifi.remove(network);
                refreshAll();
            }
        }
    };

    private NetworkLink(ConnectivityManager cm, File home) {
        this(cm, home, true);
    }

    private NetworkLink(ConnectivityManager cm, File home, boolean dualNic) {
        this.cm = cm;
        this.home = home;
        this.dualNic = dualNic;
        this.file = new File(home, "network-v4");
        this.lockFile = new File(home, "network-dns.lock");
        this.wifiIfIndexFile = new File(home, "wifi-ifindex");
        this.netHandlesFile = new File(home, "net-handles");
    }

    private void acquireLock() {
        try {
            lockRaf = new RandomAccessFile(lockFile, "rw");
            FileChannel ch = lockRaf.getChannel();
            publisherLock = ch.tryLock();
            if (publisherLock == null) {
                releaseLock();
                Log.w("iDroid", "Cannot lock network-dns.lock: already held");
            }
        } catch (IOException | RuntimeException e) {
            releaseLock();
            Log.w("iDroid", "Cannot lock network-dns.lock", e);
        }
    }

    private void releaseLock() {
        if (publisherLock != null) {
            try { publisherLock.release(); } catch (IOException | RuntimeException ignored) { }
            publisherLock = null;
        }
        if (lockRaf != null) {
            try { lockRaf.close(); } catch (IOException ignored) { }
            lockRaf = null;
        }
    }

    static synchronized void start(Context context, File home) {
        start(context, home, true);
    }

    static synchronized void start(Context context, File home, boolean dualNic) {
        ConnectivityManager cm = context.getApplicationContext().getSystemService(ConnectivityManager.class);
        if (cm == null || (current != null && current.home.equals(home) && current.dualNic == dualNic)) return;
        try {
            if (current != null) current.stopInstance();
            current = new NetworkLink(cm, home, dualNic);
            current.defaultNetwork = cm.getActiveNetwork();
            if (dualNic) current.startBindServer();
            cm.registerDefaultNetworkCallback(current);
            NetworkRequest wifiReq = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                    .build();
            cm.registerNetworkCallback(wifiReq, current.wifiCallback);
            NetworkRequest validatedReq = new NetworkRequest.Builder()
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)
                    .removeCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                    .build();
            cm.registerNetworkCallback(validatedReq, current.validatedCallback);
            NetworkRequest vpnReq = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_VPN)
                    .removeCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                    .build();
            cm.registerNetworkCallback(vpnReq, current.vpnCallback);
            current.refreshAll();
            current.acquireLock();
        } catch (RuntimeException e) {
            if (current != null) {
                current.stopInstance();
                current = null;
            }
            Log.w("iDroid", "Default network unavailable", e);
        }
    }

    static synchronized void stop() {
        if (current != null) {
            NetworkLink prev = current;
            current = null;
            prev.stopInstance();
        }
    }

    private void stopInstance() {
        try { cm.unregisterNetworkCallback(this); } catch (RuntimeException ignored) { }
        try { cm.unregisterNetworkCallback(wifiCallback); } catch (RuntimeException ignored) { }
        try { cm.unregisterNetworkCallback(validatedCallback); } catch (RuntimeException ignored) { }
        try { cm.unregisterNetworkCallback(vpnCallback); } catch (RuntimeException ignored) { }
        if (cellularRequested) {
            try { cm.unregisterNetworkCallback(cellularCallback); } catch (RuntimeException ignored) { }
            cellularRequested = false;
        }
        cellularNetwork = null;
        if (bindServer != null) {
            try { bindServer.close(); } catch (IOException ignored) { }
            bindServer = null;
        }
        if (bindListeningSocket != null) {
            try { bindListeningSocket.close(); } catch (IOException ignored) { }
            bindListeningSocket = null;
        }
        if (bindThread != null) {
            bindThread.interrupt();
            bindThread = null;
        }
        for (Runnable task : dnsExecutor.shutdownNow()) {
            if (task instanceof ResolveTask) ((ResolveTask) task).closeClient();
        }
        wifiIfIndexFile.delete();
        netHandlesFile.delete();
        releaseLock();
    }

    private boolean isVpnUnderlyingUnvalidatedWifiLocked(NetworkCapabilities caps) {
        if (wifiNetwork == null || wifiValidated) return false;
        if (Build.VERSION.SDK_INT >= 33 && caps != null) {
            @SuppressWarnings("unchecked")
            List<Network> underlying = null;
            try {
                java.lang.reflect.Method m = caps.getClass().getMethod("getUnderlyingNetworks");
                Object res = m.invoke(caps);
                if (res instanceof List) underlying = (List<Network>) res;
            } catch (Throwable ignored) {
            }
            if (underlying != null && !underlying.isEmpty()) {
                boolean hasNonWifi = false;
                boolean hasWifi = false;
                for (Network u : underlying) {
                    if (u == null) continue;
                    if (u.equals(wifiNetwork)) {
                        hasWifi = true;
                        continue;
                    }
                    try {
                        NetworkCapabilities uc = cm.getNetworkCapabilities(u);
                        if (uc != null && !uc.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)
                                && !uc.hasTransport(NetworkCapabilities.TRANSPORT_VPN)
                                && uc.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)) {
                            hasNonWifi = true;
                        }
                    } catch (RuntimeException ignored) {
                    }
                }
                return hasWifi && !hasNonWifi;
            }
        }
        // Fallback when underlying networks are unavailable: if Android's active default
        // is unvalidated Wi-Fi and no validated non-Wi-Fi network exists, treat the VPN
        // as riding on the unvalidated Wi-Fi.
        return validatedNonWifiNetworks.isEmpty() && wifiNetwork.equals(defaultNetwork);
    }

    private void updateVpnStatusLocked(Network network, NetworkCapabilities caps) {
        NetworkCapabilities nc = caps;
        if (nc == null) {
            try { nc = cm.getNetworkCapabilities(network); } catch (RuntimeException ignored) { }
        }
        if (nc == null || !nc.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) return;
        boolean validated = nc.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                && nc.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED);
        if (validated) {
            validatedVpnNetworks.add(network);
        } else {
            validatedVpnNetworks.remove(network);
        }
        if (isVpnUnderlyingUnvalidatedWifiLocked(nc)) {
            vpnOnUnvalidatedWifi.add(network);
        } else {
            vpnOnUnvalidatedWifi.remove(network);
        }
    }

    private void reevaluateVpnUnderlaysLocked() {
        for (Network vpn : vpnNetworks) {
            updateVpnStatusLocked(vpn, null);
        }
    }

    private void updateValidatedNetworkLocked(Network network, NetworkCapabilities caps) {
        NetworkCapabilities nc = caps;
        if (nc == null) {
            try { nc = cm.getNetworkCapabilities(network); } catch (RuntimeException ignored) { }
        }
        if (nc == null) return;
        if (nc.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) {
            vpnNetworks.add(network);
            updateVpnStatusLocked(network, nc);
            return;
        }
        if (nc.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) {
            // Never place Wi-Fi into en1's non-Wi-Fi candidate sets.
            nonWifiNetworks.remove(network);
            validatedNonWifiNetworks.remove(network);
            return;
        }
        if (nc.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)) {
            nonWifiNetworks.add(network);
            if (nc.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)) {
                validatedNonWifiNetworks.add(network);
            } else {
                validatedNonWifiNetworks.remove(network);
            }
            reevaluateVpnUnderlaysLocked();
        }
    }

    private void syncCellularRequest() {
        boolean wantCellular = dualNic && wifiNetwork != null && !wifiValidated;
        if (wantCellular && !cellularRequested) {
            try {
                NetworkRequest req = new NetworkRequest.Builder()
                        .addTransportType(NetworkCapabilities.TRANSPORT_CELLULAR)
                        .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                        .build();
                cm.requestNetwork(req, cellularCallback);
                cellularRequested = true;
            } catch (RuntimeException e) {
                Log.w("iDroid", "Cannot request cellular WAN", e);
            }
        } else if (!wantCellular && cellularRequested) {
            try { cm.unregisterNetworkCallback(cellularCallback); } catch (RuntimeException ignored) { }
            cellularRequested = false;
            cellularNetwork = null;
        }
    }

    private void startBindServer() {
        File sockFile = new File(home, "net-bind.sock");
        sockFile.delete();
        try {
            LocalSocket local = new LocalSocket(LocalSocket.SOCKET_STREAM);
            local.bind(new LocalSocketAddress(sockFile.getAbsolutePath(),
                    LocalSocketAddress.Namespace.FILESYSTEM));
            bindListeningSocket = local;
            bindServer = new LocalServerSocket(local.getFileDescriptor());
            bindThread = new Thread(() -> runBindServer(bindServer), "iDroid-NetBind");
            bindThread.setDaemon(true);
            bindThread.start();
        } catch (IOException e) {
            if (bindListeningSocket != null) {
                try { bindListeningSocket.close(); } catch (IOException ignored) { }
                bindListeningSocket = null;
            }
            bindServer = null;
            Log.w("iDroid", "Cannot start net-bind server", e);
        }
    }

    private static final boolean NATIVE_UNBIND_LOADED = loadNativeUnbind();

    private static boolean loadNativeUnbind() {
        try {
            System.loadLibrary("idroidpanel");
            return true;
        } catch (UnsatisfiedLinkError ignored) {
            return false;
        }
    }

    private static native boolean unbindSocketFd(FileDescriptor fd);

    private final class ResolveTask implements Runnable {
        private final LocalSocket client;

        ResolveTask(LocalSocket client) {
            this.client = client;
        }

        void closeClient() {
            try { client.close(); } catch (IOException ignored) { }
        }

        @Override public void run() {
            handleResolveClient(client);
        }
    }

    private final ThreadPoolExecutor dnsExecutor = createDnsExecutor();

    private static ThreadPoolExecutor createDnsExecutor() {
        ThreadPoolExecutor exec = new ThreadPoolExecutor(
                4, 4, 30L, TimeUnit.SECONDS,
                new ArrayBlockingQueue<>(16),
                r -> {
                    Thread t = new Thread(r, "idroid-dns-resolve");
                    t.setDaemon(true);
                    return t;
                },
                new ThreadPoolExecutor.AbortPolicy());
        exec.allowCoreThreadTimeOut(true);
        return exec;
    }

    private void handleResolveClient(LocalSocket client) {
        try (LocalSocket c = client) {
            java.io.InputStream in = c.getInputStream();
            int hi = in.read();
            int lo = in.read();
            int len = (hi >= 0 && lo >= 0) ? ((hi << 8) | lo) : -1;
            ByteArrayOutputStream resp = new ByteArrayOutputStream(18);
            if (len > 0 && len <= 255) {
                byte[] hostBytes = new byte[len];
                int got = 0;
                while (got < len) {
                    int r = in.read(hostBytes, got, len - got);
                    if (r <= 0) break;
                    got += r;
                }
                if (got == len) {
                    String host = new String(hostBytes, StandardCharsets.UTF_8);
                    Network target = selectResolveTarget();
                    if (target != null) {
                        try {
                            InetAddress[] addrs = target.getAllByName(host);
                            ByteArrayOutputStream v4 = new ByteArrayOutputStream(16);
                            int count = 0;
                            for (InetAddress a : addrs) {
                                if (a instanceof Inet4Address && count < 4) {
                                    v4.write(a.getAddress());
                                    count++;
                                }
                            }
                            resp.write(0);
                            resp.write(count);
                            resp.write(v4.toByteArray());
                        } catch (IOException | RuntimeException e) {
                            resp.write(0);
                            resp.write(0);
                        }
                    } else {
                        resp.write(1);
                        resp.write(0);
                    }
                } else {
                    resp.write(1);
                    resp.write(0);
                }
            } else {
                resp.write(1);
                resp.write(0);
            }
            c.getOutputStream().write(resp.toByteArray());
        } catch (IOException ignored) {
        }
    }

    private void runBindServer(LocalServerSocket server) {
        while (!Thread.currentThread().isInterrupted()) {
            LocalSocket client = null;
            boolean handedOff = false;
            try {
                client = server.accept();
                int sel = client.getInputStream().read();
                if (sel == 2) {
                    // Hand off DNS resolution to a bounded worker pool so slow lookups
                    // never stall socket-binding or WAN probe acknowledgements.
                    final ResolveTask task = new ResolveTask(client);
                    try {
                        dnsExecutor.execute(task);
                        handedOff = true;
                    } catch (RejectedExecutionException ignored) {
                        task.closeClient();
                    }
                    continue;
                }
                FileDescriptor[] fds = client.getAncillaryFileDescriptors();
                int ack = 1;
                if (fds != null && fds.length > 0 && fds[0] != null) {
                    try {
                        if (sel == 3) {
                            if (NATIVE_UNBIND_LOADED && unbindSocketFd(fds[0])) ack = 0;
                        } else {
                            Network target = selectBindNetwork(sel);
                            if (target != null) {
                                target.bindSocket(fds[0]);
                                ack = 0;
                            }
                        }
                    } catch (IOException | RuntimeException ignored) {
                    } finally {
                        for (FileDescriptor fd : fds) {
                            if (fd != null) {
                                try { Os.close(fd); } catch (ErrnoException ignored) { }
                            }
                        }
                    }
                }
                client.getOutputStream().write(ack);
            } catch (IOException e) {
                if (bindServer != server) break;
            } finally {
                if (!handedOff && client != null) {
                    try { client.close(); } catch (IOException ignored) { }
                }
            }
        }
    }

    static <T> T selectEn1Target(
            Collection<T> validatedVpns,
            Set<T> vpnsOnUnvalidatedWifi,
            Collection<T> validatedNonWifi,
            T cellularNet,
            Collection<T> nonWifiNets,
            T wifiNet) {
        return selectEn1Target(validatedVpns, vpnsOnUnvalidatedWifi, validatedNonWifi,
                cellularNet, nonWifiNets, wifiNet, false);
    }

    static <T> T selectEn1Target(
            Collection<T> validatedVpns,
            Set<T> vpnsOnUnvalidatedWifi,
            Collection<T> validatedNonWifi,
            T cellularNet,
            Collection<T> nonWifiNets,
            T wifiNet,
            boolean wifiValidated) {
        return selectEn1Target(validatedVpns, vpnsOnUnvalidatedWifi, validatedNonWifi,
                cellularNet, nonWifiNets, wifiNet, wifiValidated, null);
    }

    static <T> T selectEn1Target(
            Collection<T> validatedVpns,
            Set<T> vpnsOnUnvalidatedWifi,
            Collection<T> validatedNonWifi,
            T cellularNet,
            Collection<T> nonWifiNets,
            T wifiNet,
            boolean wifiValidated,
            T defaultNet) {
        if (validatedVpns != null) {
            for (T vpn : validatedVpns) {
                if (vpn == null) continue;
                if (wifiNet != null && vpn.equals(wifiNet)) continue;
                if (vpnsOnUnvalidatedWifi != null && vpnsOnUnvalidatedWifi.contains(vpn)) continue;
                return vpn;
            }
        }
        // When Wi-Fi is validated, allow an active non-Wi-Fi default (e.g. Ethernet)
        // to take en1, but never steer en1 onto standby cellular.
        if (wifiNet != null && wifiValidated) {
            if (defaultNet != null && !defaultNet.equals(wifiNet)
                    && validatedNonWifi != null && validatedNonWifi.contains(defaultNet)) {
                return defaultNet;
            }
            return null;
        }
        if (validatedNonWifi != null) {
            if (defaultNet != null && (wifiNet == null || !defaultNet.equals(wifiNet))
                    && validatedNonWifi.contains(defaultNet)) {
                return defaultNet;
            }
            for (T n : validatedNonWifi) {
                if (n != null && (wifiNet == null || !n.equals(wifiNet))) return n;
            }
        }
        return null;
    }

    private Network activeDefaultNetworkLocked() {
        Network activeDefault = defaultNetwork;
        try {
            Network active = cm.getActiveNetwork();
            if (active != null) activeDefault = active;
        } catch (RuntimeException ignored) {
        }
        return activeDefault;
    }

    private List<Network> eligibleValidatedVpnsLocked(Network activeDefault) {
        if (validatedVpnNetworks.isEmpty()) return Collections.emptyList();
        List<Network> eligible = new ArrayList<>(validatedVpnNetworks.size());
        for (Network vpn : validatedVpnNetworks) {
            if (vpn == null) continue;
            // Preserve Android's default VPN exception even with intentional route exclusions.
            if (vpn.equals(activeDefault)) {
                eligible.add(vpn);
                continue;
            }
            try {
                LinkProperties lp = cm.getLinkProperties(vpn);
                if (lp != null && hasFullV4Default(lp)) eligible.add(vpn);
            } catch (RuntimeException ignored) {
            }
        }
        return eligible;
    }

    private boolean shouldSuppressDnsLocked(Network activeDefault) {
        if (activeDefault != null && !activeDefault.equals(defaultNetwork)
                && !capabilities.containsKey(activeDefault)) {
            NetworkCapabilities caps = null;
            try {
                caps = cm.getNetworkCapabilities(activeDefault);
            } catch (RuntimeException ignored) {
            }
            if (caps == null) return true;
            if (caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)
                    && !caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)) {
                return true;
            }
        }
        List<Network> nets = orderNetworksForWan(
                activeDefault,
                wifiNetwork,
                wifiValidated,
                cellularNetwork,
                validatedNonWifiNetworks,
                vpnNetworks,
                eligibleValidatedVpnsLocked(activeDefault),
                vpnOnUnvalidatedWifi);
        return shouldSuppressDnsForUnvalidatedVpn(activeDefault, vpnNetworks, nets);
    }

    private Network selectResolveTarget() {
        synchronized (NetworkLink.class) {
            Network activeDefault = activeDefaultNetworkLocked();
            if (shouldSuppressDnsLocked(activeDefault)) return null;
            return selectBindNetworkLocked(1, activeDefault);
        }
    }

    private Network selectBindNetwork(int selector) {
        synchronized (NetworkLink.class) {
            return selectBindNetworkLocked(selector, activeDefaultNetworkLocked());
        }
    }

    private Network selectBindNetworkLocked(int selector, Network activeDefault) {
        if (selector == 0) return wifiNetwork;
        return selectEn1Target(
                eligibleValidatedVpnsLocked(activeDefault),
                vpnOnUnvalidatedWifi,
                validatedNonWifiNetworks,
                cellularNetwork,
                nonWifiNetworks,
                wifiNetwork,
                wifiValidated,
                activeDefault);
    }

    @Override public void onAvailable(Network network) {
        synchronized (NetworkLink.class) {
            if (current != this) return;
            if (!network.equals(defaultNetwork)) capabilities.remove(network);
            defaultNetwork = network;
            recomputeWifiSelectionLocked();
            reevaluateVpnUnderlaysLocked();
            syncCellularRequest();
            refreshAll();
        }
    }

    @Override public void onLinkPropertiesChanged(Network network, LinkProperties properties) {
        synchronized (NetworkLink.class) {
            if (current != this) return;
            defaultNetwork = network;
            refreshAll();
        }
    }

    @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
        synchronized (NetworkLink.class) {
            if (current != this || !network.equals(defaultNetwork)) return;
            capabilities.put(network, caps);
            refreshAll();
        }
    }

    @Override public void onLost(Network network) {
        synchronized (NetworkLink.class) {
            if (current != this) return;
            if (network.equals(defaultNetwork)) defaultNetwork = null;
            capabilities.remove(network);
            recomputeWifiSelectionLocked();
            reevaluateVpnUnderlaysLocked();
            syncCellularRequest();
            refreshAll();
        }
    }

    private static boolean isUsableRoute(RouteInfo r) {
        return Build.VERSION.SDK_INT < 33 || r.getType() == RouteInfo.RTN_UNICAST;
    }

    // Usable IPv4 prefixes can describe a full default with /0, two /1s,
    // four /2s, or a mixture. Merge their coverage rather than special-casing /1.
    private static boolean hasFullV4Default(LinkProperties lp) {
        if (lp == null) return false;
        List<long[]> ranges = new ArrayList<>();
        for (RouteInfo r : lp.getRoutes()) {
            if (!isUsableRoute(r)) continue;
            if (!(r.getDestination().getAddress() instanceof Inet4Address)) continue;
            int prefix = r.getDestination().getPrefixLength();
            if (prefix == 0) return true;
            byte[] bytes = r.getDestination().getAddress().getAddress();
            long start = 0;
            for (byte b : bytes) start = (start << 8) | (b & 0xff);
            ranges.add(new long[] {start, start + (1L << (32 - prefix))});
        }
        ranges.sort((left, right) -> Long.compare(left[0], right[0]));
        long end = 0;
        for (long[] range : ranges) {
            if (range[0] > end) return false;
            end = Math.max(end, range[1]);
            if (end == (1L << 32)) return true;
        }
        return false;
    }

    static <T> List<T> orderNetworksForWan(
            T defaultNet,
            T wifiNet,
            boolean wifiValidated,
            T cellularNet,
            Collection<T> nonWifiNets,
            Collection<T> vpnNets) {
        return orderNetworksForWan(
                defaultNet,
                wifiNet,
                wifiValidated,
                cellularNet,
                nonWifiNets,
                vpnNets,
                Collections.emptySet(),
                Collections.emptySet());
    }

    static <T> List<T> orderNetworksForWan(
            T defaultNet,
            T wifiNet,
            boolean wifiValidated,
            T cellularNet,
            Collection<T> nonWifiNets,
            Collection<T> vpnNets,
            Collection<T> validatedVpns,
            Set<T> vpnsOnUnvalidatedWifi) {
        LinkedHashSet<T> ordered = new LinkedHashSet<>();
        boolean preferNonWifi = wifiNet != null && !wifiValidated;
        if (preferNonWifi) {
            // Keep route/DNS publication strictly aligned with selectEn1Target(): only validated
            // VPNs (not riding unvalidated Wi-Fi) and validated non-Wi-Fi networks qualify for en1.
            T primary = selectEn1Target(
                    validatedVpns,
                    vpnsOnUnvalidatedWifi,
                    nonWifiNets,
                    cellularNet,
                    nonWifiNets,
                    wifiNet,
                    wifiValidated,
                    defaultNet);
            if (primary != null) ordered.add(primary);
            if (validatedVpns != null) {
                for (T vpn : validatedVpns) {
                    if (vpn == null || vpn.equals(wifiNet)) continue;
                    if (vpnsOnUnvalidatedWifi != null && vpnsOnUnvalidatedWifi.contains(vpn)) continue;
                    ordered.add(vpn);
                }
            }
            if (nonWifiNets != null) {
                for (T n : nonWifiNets) {
                    if (n != null && !n.equals(wifiNet)) ordered.add(n);
                }
            }
            return new ArrayList<>(ordered);
        }
        if (wifiNet == null) {
            T en1Target = selectEn1Target(validatedVpns, vpnsOnUnvalidatedWifi, nonWifiNets,
                    cellularNet, nonWifiNets, null, false, defaultNet);
            if (en1Target != null) ordered.add(en1Target);
        }
        if (validatedVpns != null) {
            for (T vpn : validatedVpns) {
                if (vpn == null || (wifiNet != null && vpn.equals(wifiNet))) continue;
                if (vpnsOnUnvalidatedWifi != null && vpnsOnUnvalidatedWifi.contains(vpn)) continue;
                ordered.add(vpn);
            }
        }
        if (defaultNet != null && (wifiNet == null || !wifiValidated
                || defaultNet.equals(wifiNet)
                || (nonWifiNets != null && nonWifiNets.contains(defaultNet)))) {
            // When Wi-Fi is absent, exclude unvalidated VPNs from DNS/route precedence
            // and place the default after any selectEn1Target()-chosen validated network.
            boolean unvalidatedVpn = wifiNet == null
                    && vpnNets != null && vpnNets.contains(defaultNet)
                    && (validatedVpns == null || !validatedVpns.contains(defaultNet));
            if (!unvalidatedVpn) {
                if (wifiNet == null && nonWifiNets != null && !nonWifiNets.isEmpty()) {
                    ordered.addAll(nonWifiNets);
                }
                ordered.add(defaultNet);
            }
        }
        if (wifiNet != null) {
            ordered.add(wifiNet);
            // When Wi-Fi is validated, prefer en0 and avoid exposing standby non-Wi-Fi networks on en1.
            if (wifiValidated) return new ArrayList<>(ordered);
        }
        if (cellularNet != null) ordered.add(cellularNet);
        if (nonWifiNets != null) ordered.addAll(nonWifiNets);
        return new ArrayList<>(ordered);
    }

    static <T> boolean shouldSuppressDnsForUnvalidatedVpn(
            T defaultNet,
            Collection<T> vpnNets,
            Collection<T> orderedWanNets) {
        return defaultNet != null
                && vpnNets != null && vpnNets.contains(defaultNet)
                && (orderedWanNets == null || !orderedWanNets.contains(defaultNet));
    }

    private static final class OrderedLinks {
        final List<LinkSnapshot> snapshots;
        final boolean suppressDns;
        OrderedLinks(List<LinkSnapshot> snapshots, boolean suppressDns) {
            this.snapshots = snapshots;
            this.suppressDns = suppressDns;
        }
    }

    private OrderedLinks collectOrderedLinkProperties() {
        Network activeDefault = activeDefaultNetworkLocked();
        List<Network> nets = orderNetworksForWan(
                activeDefault,
                wifiNetwork,
                wifiValidated,
                cellularNetwork,
                validatedNonWifiNetworks,
                vpnNetworks,
                eligibleValidatedVpnsLocked(activeDefault),
                vpnOnUnvalidatedWifi);
        boolean suppressDns = shouldSuppressDnsForUnvalidatedVpn(activeDefault, vpnNetworks, nets);
        List<LinkSnapshot> out = new ArrayList<>(nets.size());
        for (Network n : nets) {
            try {
                LinkProperties lp = cm.getLinkProperties(n);
                if (lp == null) continue;
                // Only publish a non-default VPN when it carries a full IPv4 default route.
                if (vpnNetworks.contains(n) && !n.equals(activeDefault) && !hasFullV4Default(lp)) {
                    continue;
                }
                out.add(snapshot(n, lp));
            } catch (RuntimeException ignored) {
            }
        }
        return new OrderedLinks(out, suppressDns);
    }

    private static final class LinkSnapshot {
        final LinkProperties properties;
        final int flags;
        LinkSnapshot(LinkProperties properties, int flags) {
            this.properties = properties;
            this.flags = flags;
        }
    }

    private LinkSnapshot snapshot(Network network, LinkProperties properties) {
        int value = indexBits(properties.getInterfaceName());
        // The delivered callback is authoritative; a synchronous query inside
        // that callback can still return the preceding capabilities.
        try { value |= flags(capabilities.containsKey(network)
                ? capabilities.get(network) : cm.getNetworkCapabilities(network)); }
        catch (RuntimeException ignored) { }
        return new LinkSnapshot(properties, value);
    }

    // network-v4 uses the transport bits and host index from tiann/iDroid #1685.
    // Cost is independent of transport, including on VPNs and metered Wi-Fi.
    private static int flags(NetworkCapabilities caps) {
        if (caps == null) return 0;
        int value = 4 | 32;  // transport known, cost known
        boolean unmetered = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED)
                || (Build.VERSION.SDK_INT >= 30 &&
                    caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_TEMPORARILY_NOT_METERED));
        if (!unmetered) value |= 64;
        if (caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                && !caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) {
            if (caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) value |= 2;
            if (caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) value |= 8;
            if (caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) value |= 16;
        }
        return value;
    }

    private static int indexBits(String name) {
        if (name == null) return 0;
        try {
            int index = Os.if_nametoindex(name);
            return index > 0 && index <= 0xffffff ? index << 8 : 0;
        } catch (SecurityException hidden) {
            return 0;  // The route remains usable when Android hides the interface.
        }
    }

    // Select the default gateway for a LinkProperties that already satisfies hasFullV4Default().
    // Prefer an explicit usable IPv4 /0 default route (including a zero gateway for a direct
    // route) so a preceding /1 split-default route cannot override it; fall back to /1 routes
    // only when no explicit /0 default route is present.
    static byte[] selectDefaultGateway(List<RouteInfo> routes) {
        byte[] halfGateway = null;
        for (RouteInfo r : routes) {
            if (!isUsableRoute(r)) continue;
            if (!(r.getDestination().getAddress() instanceof Inet4Address)) continue;
            if (r.isDefaultRoute()) {
                if (r.getGateway() instanceof Inet4Address && !r.getGateway().isAnyLocalAddress()) {
                    return r.getGateway().getAddress();
                }
                return new byte[4];
            }
            if (halfGateway == null && r.getDestination().getPrefixLength() == 1) {
                int first = r.getDestination().getAddress().getAddress()[0] & 0xff;
                if ((first == 0 || first == 128)
                        && r.getGateway() instanceof Inet4Address
                        && !r.getGateway().isAnyLocalAddress()) {
                    halfGateway = r.getGateway().getAddress();
                }
            }
        }
        return halfGateway != null ? halfGateway : new byte[4];
    }

    // 16-byte IPv4 records: address, mask, gateway, flags (bit 0: default), all network order.
    private void refreshAll() {
        OrderedLinks ordered = collectOrderedLinkProperties();
        suppressDns = ordered.suppressDns;
        List<LinkSnapshot> snapshots = ordered.snapshots;
        List<LinkProperties> allProps = new ArrayList<>(snapshots.size());
        for (LinkSnapshot snapshot : snapshots) allProps.add(snapshot.properties);
        File tmp = new File(home, "network-v4.tmp");
        try {
            LinkedHashSet<Integer> writtenAddrs = new LinkedHashSet<>();
            try (DataOutputStream out = new DataOutputStream(new FileOutputStream(tmp))) {
                for (LinkSnapshot snapshot : snapshots) {
                    LinkProperties properties = snapshot.properties;
                    boolean hasDefault = hasFullV4Default(properties);
                    byte[] gateway = hasDefault ? selectDefaultGateway(properties.getRoutes()) : new byte[4];
                    for (LinkAddress a : properties.getLinkAddresses()) {
                        if (!(a.getAddress() instanceof Inet4Address)) continue;
                        byte[] addrBytes = a.getAddress().getAddress();
                        int ipInt = ((addrBytes[0] & 0xff) << 24) | ((addrBytes[1] & 0xff) << 16)
                                | ((addrBytes[2] & 0xff) << 8) | (addrBytes[3] & 0xff);
                        if (ipInt == 0 || !writtenAddrs.add(ipInt)) continue;
                        int prefix = a.getPrefixLength();
                        int mask = prefix <= 0 ? 0 : -1 << (32 - prefix);
                        out.write(addrBytes);
                        out.writeInt(mask);
                        out.write(gateway);
                        out.writeInt(snapshot.flags | (hasDefault ? 1 : 0));
                    }
                }
            }
            writeWifiIfIndex();
            writeNetHandles();
            writeDns(ordered.suppressDns ? Collections.emptyList() : allProps);
            if (!tmp.renameTo(file)) throw new IOException("Cannot publish IPv4 routes");
            WifiLink.refresh();
        } catch (IOException e) {
            tmp.delete();
            file.delete();
            writeDns(null);
            Log.w("iDroid", "Cannot update network-v4", e);
        }
    }

    // Active DNS servers, one per line (IPv4 servers first so carrier IPv6 resolvers do not
    // crowd them out), for the kernel's UDP resolver fallback and idroid-dns's ServerAddresses.
    // Publishes an empty list when strict or active opportunistic Private DNS is enabled.
    private void writeWifiIfIndex() {
        int index = 0;
        if (wifiNetwork != null) {
            try {
                LinkProperties lp = cm.getLinkProperties(wifiNetwork);
                if (lp != null) {
                    String name = lp.getInterfaceName();
                    if (name != null && !name.isEmpty()) {
                        int idx = Os.if_nametoindex(name);
                        if (idx > 1) index = idx;
                    }
                }
            } catch (RuntimeException ignored) {
            }
        }
        File tmp = new File(home, "wifi-ifindex.tmp");
        try {
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                out.write((index + "\n").getBytes(StandardCharsets.US_ASCII));
            }
            if (!tmp.renameTo(wifiIfIndexFile)) tmp.delete();
        } catch (IOException ignored) {
            tmp.delete();
        }
    }

    private void writeNetHandles() {
        long en0Handle = 0L;
        long en1Handle = 0L;
        synchronized (NetworkLink.class) {
            if (wifiNetwork != null) {
                try { en0Handle = wifiNetwork.getNetworkHandle(); } catch (RuntimeException ignored) { }
            }
            Network en1 = selectBindNetwork(1);
            if (en1 != null) {
                try { en1Handle = en1.getNetworkHandle(); } catch (RuntimeException ignored) { }
            }
        }
        String content = en0Handle + "\n" + en1Handle + "\n";
        byte[] bytes = content.getBytes(StandardCharsets.US_ASCII);
        try {
            if (netHandlesFile.isFile() && java.util.Arrays.equals(bytes, Files.readAllBytes(netHandlesFile.toPath()))) {
                return;
            }
        } catch (IOException ignored) {
        }
        File tmp = new File(home, "net-handles.tmp");
        try {
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                out.write(bytes);
            }
            if (!tmp.renameTo(netHandlesFile)) tmp.delete();
        } catch (IOException ignored) {
            tmp.delete();
        }
    }

    private void writeDns(List<LinkProperties> allProps) {
        File dns = new File(home, "network-dns");
        File tmp = new File(home, "network-dns.tmp");
        try {
            ByteArrayOutputStream bytes = new ByteArrayOutputStream();
            try (DataOutputStream out = new DataOutputStream(bytes)) {
                if (allProps != null && !allProps.isEmpty()) {
                    LinkProperties primary = allProps.get(0);
                    if (!privateDnsActive(primary)) {
                        LinkedHashSet<String> v4Servers = new LinkedHashSet<>();
                        LinkedHashSet<String> v6Servers = new LinkedHashSet<>();
                        // Use the leading (VPN or primary) network's resolvers alone whenever it
                        // supplies any, falling back to the underlying network only for split VPNs
                        // that carry no DNS servers of their own.
                        for (LinkProperties lp : allProps) {
                            if (privateDnsActive(lp)) break;
                            for (InetAddress a : lp.getDnsServers()) {
                                if (a == null || a.isAnyLocalAddress() || a.isLoopbackAddress()) continue;
                                String host = a.getHostAddress();
                                if (host == null || host.isEmpty()) continue;
                                if (a instanceof Inet4Address) {
                                    if (v4Servers.size() < 4) v4Servers.add(host);
                                } else {
                                    if (v6Servers.size() < 4) v6Servers.add(host);
                                }
                            }
                            if (!v4Servers.isEmpty() || !v6Servers.isEmpty()) break;
                        }
                        LinkedHashSet<String> servers = new LinkedHashSet<>(v4Servers);
                        for (String v6 : v6Servers) {
                            if (servers.size() >= 8) break;
                            servers.add(v6);
                        }
                        for (String host : servers) {
                            out.write((host + "\n").getBytes(StandardCharsets.UTF_8));
                        }
                    }
                }
            }
            byte[] next = bytes.toByteArray();
            // A duplicate callback must not lose a valid publication to a failed
            // staging write. Compare the file itself: absence is not an empty policy.
            try {
                if (Files.isRegularFile(dns.toPath(), LinkOption.NOFOLLOW_LINKS) && dns.length() == next.length
                        && Arrays.equals(next, Files.readAllBytes(dns.toPath()))) return;
            } catch (IOException ignored) {
                // An unreadable publication still needs replacing.
            }
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                out.write(next);
            }
            if (!tmp.renameTo(dns)) throw new IOException("Cannot publish DNS servers");
        } catch (IOException e) {
            tmp.delete();
            dns.delete();
        }
    }

    static boolean privateDnsActive(LinkProperties lp) {
        if (lp == null || Build.VERSION.SDK_INT < 28) return false;
        String server = lp.getPrivateDnsServerName();
        return (server != null && !server.isEmpty()) || lp.isPrivateDnsActive();
    }
}
