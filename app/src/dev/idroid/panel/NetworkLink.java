// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.RouteInfo;
import android.os.Build;
import android.util.Log;

import java.io.DataOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;

/**
 * Publishes active IPv4 prefixes, next-hop gateways, and DNS servers across both the underlying
 * default network and any active TUN VPN (e.g. FlClash / Mihomo / WireGuard) or 464XLAT CLAT link,
 * which an app UID cannot read via AF_NETLINK RTM_GETROUTE under Android SELinux.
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
    private final File file;
    private Network defaultNetwork;
    private final LinkedHashSet<Network> vpnNetworks = new LinkedHashSet<>();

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
        this.file = new File(home, "network-v4");
    }

    static synchronized void start(Context context, File home) {
        ConnectivityManager cm = context.getApplicationContext().getSystemService(ConnectivityManager.class);
        if (cm == null || (current != null && current.file.getParentFile().equals(home))) return;
        try {
            if (current != null) {
                try { cm.unregisterNetworkCallback(current); } catch (RuntimeException ignored) { }
                try { cm.unregisterNetworkCallback(current.vpnCallback); } catch (RuntimeException ignored) { }
            }
            current = new NetworkLink(cm, home);
            current.defaultNetwork = cm.getActiveNetwork();
            current.refreshAll();
            cm.registerDefaultNetworkCallback(current);
            NetworkRequest vpnReq = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_VPN)
                    .removeCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                    .build();
            cm.registerNetworkCallback(vpnReq, current.vpnCallback);
        } catch (RuntimeException e) {
            current = null;
            Log.w("iDroid", "Default network unavailable", e);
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

    @SuppressWarnings("deprecation")
    private List<LinkProperties> collectOrderedLinkProperties() {
        LinkedHashSet<Network> nets = new LinkedHashSet<>();
        try {
            Network active = cm.getActiveNetwork();
            if (active != null) nets.add(active);
        } catch (RuntimeException ignored) {
        }
        nets.addAll(vpnNetworks);
        if (defaultNetwork != null) nets.add(defaultNetwork);
        try {
            Network[] all = cm.getAllNetworks();
            if (all != null) {
                for (Network n : all) {
                    if (n != null) nets.add(n);
                }
            }
        } catch (RuntimeException ignored) {
        }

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
        File tmp = new File(file.getParentFile(), "network-v4.tmp");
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
            if (!tmp.renameTo(file)) throw new IOException("Cannot publish IPv4 routes");
            writeDns(allProps);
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
        File dns = new File(file.getParentFile(), "network-dns");
        File tmp = new File(file.getParentFile(), "network-dns.tmp");
        try {
            try (DataOutputStream out = new DataOutputStream(new FileOutputStream(tmp))) {
                if (allProps != null && !allProps.isEmpty()) {
                    LinkProperties primary = allProps.get(0);
                    if (!privateDnsActive(primary)) {
                        LinkedHashSet<String> servers = new LinkedHashSet<>();
                        for (LinkProperties lp : allProps) {
                            if (privateDnsActive(lp)) continue;
                            for (InetAddress a : lp.getDnsServers()) {
                                String host = a.getHostAddress();
                                if (host != null && !host.isEmpty()) {
                                    servers.add(host);
                                    if (servers.size() >= 4) break;
                                }
                            }
                            if (servers.size() >= 4) break;
                        }
                        for (String host : servers) {
                            out.write((host + "\n").getBytes(StandardCharsets.UTF_8));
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

    private static boolean privateDnsActive(LinkProperties properties) {
        return Build.VERSION.SDK_INT >= 28
                && (properties.getPrivateDnsServerName() != null || properties.isPrivateDnsActive());
    }
}
