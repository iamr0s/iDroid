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

import java.io.DataOutputStream;
import java.io.File;
import java.io.FileDescriptor;
import java.io.FileOutputStream;
import java.io.IOException;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collection;
import java.util.LinkedHashSet;
import java.util.List;

/**
 * Publishes active IPv4 prefixes, gateways, and DNS servers for ikernel's dual-NIC
 * routing (en0 = Wi-Fi, en1 = non-Wi-Fi WAN), and provides an SCM_RIGHTS socket-binding
 * server (<home>/net-bind.sock) so en1 traffic can bind directly to cellular/non-Wi-Fi
 * networks via Network.bindSocket() even when an unvalidated Wi-Fi AP holds the OS
 * default route.
 */
final class NetworkLink extends ConnectivityManager.NetworkCallback {
    private static final InetAddress PROBE_V4;
    static {
        InetAddress a = null;
        try {
            // RFC 5737 TEST-NET-1 (192.0.2.1), matching kernel/bsd_if.cpp ipv4_source(0xc0000201).
            a = InetAddress.getByAddress(new byte[]{(byte) 192, 0, 2, 1});
        } catch (IOException ignored) {
        }
        PROBE_V4 = a;
    }

    private static NetworkLink current;
    private final ConnectivityManager cm;
    private final File home;
    private final File file;
    private Network defaultNetwork;
    private Network wifiNetwork;
    private boolean wifiValidated;
    private Network cellularNetwork;
    private boolean cellularRequested;
    private final LinkedHashSet<Network> nonWifiNetworks = new LinkedHashSet<>();
    private final LinkedHashSet<Network> vpnNetworks = new LinkedHashSet<>();
    private LocalServerSocket bindServer;
    private Thread bindThread;

    private final ConnectivityManager.NetworkCallback wifiCallback = new ConnectivityManager.NetworkCallback() {
        @Override public void onAvailable(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                wifiNetwork = network;
                NetworkCapabilities caps = null;
                try { caps = cm.getNetworkCapabilities(network); } catch (RuntimeException ignored) { }
                wifiValidated = caps != null && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED);
                syncCellularRequest();
                refreshAll();
            }
        }

        @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                wifiNetwork = network;
                boolean validated = caps != null && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED);
                if (validated == wifiValidated) return;
                wifiValidated = validated;
                syncCellularRequest();
                refreshAll();
            }
        }

        @Override public void onLinkPropertiesChanged(Network network, LinkProperties properties) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                wifiNetwork = network;
                refreshAll();
            }
        }

        @Override public void onLost(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                if (network.equals(wifiNetwork)) {
                    wifiNetwork = null;
                    wifiValidated = false;
                    syncCellularRequest();
                    refreshAll();
                }
            }
        }
    };

    private final ConnectivityManager.NetworkCallback cellularCallback = new ConnectivityManager.NetworkCallback() {
        @Override public void onAvailable(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                cellularNetwork = network;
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
                if (network.equals(cellularNetwork)) {
                    cellularNetwork = null;
                    refreshAll();
                }
            }
        }

        @Override public void onUnavailable() {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                cellularNetwork = null;
                refreshAll();
            }
        }
    };

    private final ConnectivityManager.NetworkCallback nonWifiCallback = new ConnectivityManager.NetworkCallback() {
        @Override public void onAvailable(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                if (isNonWifiInternet(network)) {
                    nonWifiNetworks.add(network);
                    refreshAll();
                }
            }
        }

        @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                if (caps != null && !caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)
                        && !caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)
                        && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)) {
                    if (nonWifiNetworks.add(network)) refreshAll();
                } else if (nonWifiNetworks.remove(network)) {
                    refreshAll();
                }
            }
        }

        @Override public void onLinkPropertiesChanged(Network network, LinkProperties properties) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                if (nonWifiNetworks.contains(network)) refreshAll();
            }
        }

        @Override public void onLost(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                if (nonWifiNetworks.remove(network)) refreshAll();
            }
        }
    };

    private final ConnectivityManager.NetworkCallback vpnCallback = new ConnectivityManager.NetworkCallback() {
        @Override public void onAvailable(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                vpnNetworks.add(network);
                refreshAll();
            }
        }

        @Override public void onLinkPropertiesChanged(Network network, LinkProperties properties) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                vpnNetworks.add(network);
                refreshAll();
            }
        }

        @Override public void onLost(Network network) {
            synchronized (NetworkLink.class) {
                if (current != NetworkLink.this) return;
                vpnNetworks.remove(network);
                refreshAll();
            }
        }
    };

    private NetworkLink(ConnectivityManager cm, File home) {
        this.cm = cm;
        this.home = home;
        this.file = new File(home, "network-v4");
    }

    static synchronized void start(Context context, File home) {
        ConnectivityManager cm = context.getApplicationContext().getSystemService(ConnectivityManager.class);
        if (cm == null || (current != null && current.home.equals(home))) return;
        try {
            if (current != null) current.stop();
            current = new NetworkLink(cm, home);
            current.defaultNetwork = cm.getActiveNetwork();
            current.startBindServer();
            cm.registerDefaultNetworkCallback(current);
            NetworkRequest wifiReq = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                    .build();
            cm.registerNetworkCallback(wifiReq, current.wifiCallback);
            NetworkRequest nonWifiReq = new NetworkRequest.Builder()
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                    .build();
            cm.registerNetworkCallback(nonWifiReq, current.nonWifiCallback);
            NetworkRequest vpnReq = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_VPN)
                    .removeCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                    .build();
            cm.registerNetworkCallback(vpnReq, current.vpnCallback);
            current.refreshAll();
        } catch (RuntimeException e) {
            current = null;
            Log.w("iDroid", "Default network unavailable", e);
        }
    }

    private void stop() {
        try { cm.unregisterNetworkCallback(this); } catch (RuntimeException ignored) { }
        try { cm.unregisterNetworkCallback(wifiCallback); } catch (RuntimeException ignored) { }
        try { cm.unregisterNetworkCallback(nonWifiCallback); } catch (RuntimeException ignored) { }
        try { cm.unregisterNetworkCallback(vpnCallback); } catch (RuntimeException ignored) { }
        if (cellularRequested) {
            try { cm.unregisterNetworkCallback(cellularCallback); } catch (RuntimeException ignored) { }
            cellularRequested = false;
        }
        if (bindServer != null) {
            try { bindServer.close(); } catch (IOException ignored) { }
            bindServer = null;
        }
        if (bindThread != null) bindThread.interrupt();
    }

    private boolean isNonWifiInternet(Network network) {
        try {
            NetworkCapabilities caps = cm.getNetworkCapabilities(network);
            return caps != null
                    && !caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)
                    && !caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)
                    && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET);
        } catch (RuntimeException e) {
            return false;
        }
    }

    private void syncCellularRequest() {
        boolean wantCellular = wifiNetwork != null && !wifiValidated;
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
            bindServer = new LocalServerSocket(local.getFileDescriptor());
            bindThread = new Thread(() -> runBindServer(bindServer), "iDroid-NetBind");
            bindThread.setDaemon(true);
            bindThread.start();
        } catch (IOException e) {
            Log.w("iDroid", "Cannot start net-bind server", e);
        }
    }

    private void runBindServer(LocalServerSocket server) {
        while (!Thread.currentThread().isInterrupted()) {
            try (LocalSocket client = server.accept()) {
                int sel = client.getInputStream().read();
                FileDescriptor[] fds = client.getAncillaryFileDescriptors();
                int ack = 1;
                if (fds != null && fds.length > 0 && fds[0] != null) {
                    try {
                        Network target = selectBindNetwork(sel);
                        if (target != null) {
                            target.bindSocket(fds[0]);
                            ack = 0;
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
            }
        }
    }

    private Network selectBindNetwork(int selector) {
        synchronized (NetworkLink.class) {
            if (selector == 0) return wifiNetwork;
            if (cellularNetwork != null) return cellularNetwork;
            if (!nonWifiNetworks.isEmpty()) return nonWifiNetworks.iterator().next();
            if (defaultNetwork != null && !defaultNetwork.equals(wifiNetwork)) return defaultNetwork;
            return null;
        }
    }

    @Override public void onAvailable(Network network) {
        synchronized (NetworkLink.class) {
            if (current != this) return;
            defaultNetwork = network;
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

    @Override public void onLost(Network network) {
        synchronized (NetworkLink.class) {
            if (current != this) return;
            if (network.equals(defaultNetwork)) defaultNetwork = null;
            refreshAll();
        }
    }

    static <T> List<T> orderNetworksForWan(
            T defaultNet,
            T wifiNet,
            boolean wifiValidated,
            T cellularNet,
            Collection<T> nonWifiNets,
            Collection<T> vpnNets) {
        LinkedHashSet<T> ordered = new LinkedHashSet<>();
        boolean preferNonWifi = wifiNet != null && !wifiValidated;
        if (preferNonWifi) {
            if (vpnNets != null) ordered.addAll(vpnNets);
            if (cellularNet != null) ordered.add(cellularNet);
            if (nonWifiNets != null) ordered.addAll(nonWifiNets);
            if (defaultNet != null && !defaultNet.equals(wifiNet)) ordered.add(defaultNet);
            return new ArrayList<>(ordered);
        }
        if (defaultNet != null) ordered.add(defaultNet);
        if (vpnNets != null) ordered.addAll(vpnNets);
        if (wifiNet != null) {
            ordered.add(wifiNet);
            // When Wi-Fi is validated, prefer en0 and avoid exposing standby non-Wi-Fi networks on en1.
            if (wifiValidated) return new ArrayList<>(ordered);
        }
        if (cellularNet != null) ordered.add(cellularNet);
        if (nonWifiNets != null) ordered.addAll(nonWifiNets);
        return new ArrayList<>(ordered);
    }

    @SuppressWarnings("deprecation")
    private List<LinkProperties> collectOrderedLinkProperties() {
        Network activeDefault = defaultNetwork;
        try {
            Network active = cm.getActiveNetwork();
            if (active != null) activeDefault = active;
        } catch (RuntimeException ignored) {
        }
        List<Network> nets = orderNetworksForWan(
                activeDefault, wifiNetwork, wifiValidated, cellularNetwork, nonWifiNetworks, vpnNetworks);
        List<LinkProperties> out = new ArrayList<>(nets.size());
        for (Network n : nets) {
            try {
                LinkProperties lp = cm.getLinkProperties(n);
                if (lp != null) out.add(lp);
            } catch (RuntimeException ignored) {
            }
        }
        return out;
    }

    // One 16-byte record per IPv4 address (address, mask, gateway, has_default in network byte order).
    private void refreshAll() {
        List<LinkProperties> allProps = collectOrderedLinkProperties();
        File tmp = new File(home, "network-v4.tmp");
        try {
            LinkedHashSet<Integer> writtenAddrs = new LinkedHashSet<>();
            try (DataOutputStream out = new DataOutputStream(new FileOutputStream(tmp))) {
                for (LinkProperties properties : allProps) {
                    byte[] gateway = new byte[4];
                    boolean hasDefault = false;
                    for (RouteInfo r : properties.getRoutes()) {
                        boolean internetRoute = r.isDefaultRoute()
                                || (PROBE_V4 != null && r.matches(PROBE_V4));
                        if (internetRoute && r.getDestination().getAddress() instanceof Inet4Address) {
                            hasDefault = true;
                            if (r.getGateway() instanceof Inet4Address && !r.getGateway().isAnyLocalAddress()) {
                                gateway = r.getGateway().getAddress();
                            }
                            if (r.isDefaultRoute()) break;
                        }
                    }
                    boolean hasGateway = (gateway[0] | gateway[1] | gateway[2] | gateway[3]) != 0;
                    for (LinkAddress a : properties.getLinkAddresses()) {
                        if (!(a.getAddress() instanceof Inet4Address)) continue;
                        byte[] addrBytes = a.getAddress().getAddress();
                        int ipInt = ((addrBytes[0] & 0xff) << 24) | ((addrBytes[1] & 0xff) << 16)
                                | ((addrBytes[2] & 0xff) << 8) | (addrBytes[3] & 0xff);
                        if (ipInt == 0 || !writtenAddrs.add(ipInt)) continue;
                        int prefix = a.getPrefixLength();
                        if (hasDefault && !hasGateway && prefix > 30) {
                            // 464XLAT CLAT (192.0.0.4/32) and /32 WireGuard TUN interfaces need a /30
                            // subnet so configd IPMonitor sees an on-subnet Ethernet router != addr.
                            prefix = 30;
                        }
                        int mask = prefix <= 0 ? 0 : -1 << (32 - prefix);
                        byte[] entryGw = gateway;
                        if (hasDefault && !hasGateway && prefix > 0 && prefix <= 30) {
                            int hostPart = ipInt & ~mask;
                            int peerInt = (ipInt & mask) | (hostPart == 1 ? 2 : 1);
                            entryGw = new byte[]{
                                    (byte) (peerInt >>> 24),
                                    (byte) (peerInt >>> 16),
                                    (byte) (peerInt >>> 8),
                                    (byte) peerInt
                            };
                        }
                        out.write(addrBytes);
                        out.writeInt(mask);
                        out.write(entryGw);
                        out.writeInt(hasDefault ? 1 : 0);
                    }
                }
            }
            writeDns(allProps);
            if (!tmp.renameTo(file)) throw new IOException("Cannot publish IPv4 routes");
            WifiLink.refresh();
        } catch (IOException e) {
            tmp.delete();
            file.delete();
            writeDns(null);
            Log.w("iDroid", "Cannot update network-v4", e);
        }
    }

    // Active DNS servers, one per line, for the kernel's UDP resolver fallback when Android's
    // dnsproxyd socket is unreachable. Respects strict/opportunistic Private DNS policy.
    private void writeDns(List<LinkProperties> allProps) {
        File dns = new File(home, "network-dns");
        File tmp = new File(home, "network-dns.tmp");
        try {
            try (DataOutputStream out = new DataOutputStream(new FileOutputStream(tmp))) {
                if (allProps != null && !allProps.isEmpty()) {
                    LinkProperties primary = allProps.get(0);
                    if (!privateDnsActive(primary)) {
                        LinkedHashSet<String> v4Servers = new LinkedHashSet<>();
                        LinkedHashSet<String> v6Servers = new LinkedHashSet<>();
                        for (LinkProperties lp : allProps) {
                            if (privateDnsActive(lp)) continue;
                            for (InetAddress a : lp.getDnsServers()) {
                                if (a == null || a.isAnyLocalAddress() || a.isLoopbackAddress()) continue;
                                String hostAddr = a.getHostAddress();
                                if (hostAddr == null || hostAddr.isEmpty()) continue;
                                if (a instanceof Inet4Address) {
                                    if (v4Servers.size() < 4) v4Servers.add(hostAddr);
                                } else {
                                    if (v6Servers.size() < 4) v6Servers.add(hostAddr);
                                }
                            }
                        }
                        LinkedHashSet<String> servers = new LinkedHashSet<>(v4Servers);
                        for (String v6 : v6Servers) {
                            if (servers.size() >= 8) break;
                            servers.add(v6);
                        }
                        for (String hostAddr : servers) {
                            out.write((hostAddr + "\n").getBytes(StandardCharsets.UTF_8));
                        }
                    }
                }
            }
            if (!tmp.renameTo(dns)) throw new IOException("Cannot publish DNS servers");
        } catch (IOException e) {
            tmp.delete();
            dns.delete();
            Log.w("iDroid", "Cannot update network-dns", e);
        }
    }

    static boolean privateDnsActive(LinkProperties properties) {
        return Build.VERSION.SDK_INT >= 28
                && (properties.getPrivateDnsServerName() != null || properties.isPrivateDnsActive());
    }
}
