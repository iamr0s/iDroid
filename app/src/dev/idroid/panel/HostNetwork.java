// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.os.Build;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;

/**
 * Bridges non-root Android network state (online/offline, Wi-Fi vs cellular vs ethernet,
 * metered/expensive) over {@link PanelLink} into ikernel's NECP path evaluator (bsd_net.cpp),
 * and publishes Android's active default network DNS servers (including VPN Tun DNS such as
 * FlClash 172.19.0.2, Wi-Fi router DNS, or 5G cellular DNS) to both ikernel and iOS configd.
 */
final class HostNetwork {
    private static final String TAG = "iDroid";

    static final int TRANSPORT_NONE = 0;
    static final int TRANSPORT_WIFI = 1;
    static final int TRANSPORT_CELLULAR = 2;
    static final int TRANSPORT_ETHERNET = 3;

    private final Context appContext;
    private final ConnectivityManager cm;
    private volatile PanelLink link;
    private boolean started;

    private volatile boolean online;
    private volatile int transport = TRANSPORT_NONE;
    private volatile int flags;
    private volatile boolean haveState;
    private String lastNetworkDns = null;
    private String lastGuestDns = null;

    private final ConnectivityManager.NetworkCallback callback = new ConnectivityManager.NetworkCallback() {
        @Override
        public void onAvailable(Network network) {
            refresh(network);
        }

        @Override
        public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
            applyCapabilities(caps);
            if (cm != null) {
                try {
                    publishDnsServers(cm.getLinkProperties(network));
                } catch (RuntimeException ignored) {
                }
            }
        }

        @Override
        public void onLinkPropertiesChanged(Network network, LinkProperties lp) {
            publishDnsServers(lp);
        }

        @Override
        public void onLost(Network network) {
            refresh(null);
        }
    };

    HostNetwork(Context context) {
        this.appContext = context.getApplicationContext();
        this.cm = (ConnectivityManager) this.appContext.getSystemService(Context.CONNECTIVITY_SERVICE);
    }

    void setLink(PanelLink link) {
        this.link = link;
    }

    void start() {
        if (started || cm == null) return;
        started = true;
        try {
            refresh(cm.getActiveNetwork());
            cm.registerDefaultNetworkCallback(callback);
        } catch (RuntimeException e) {
            Log.w(TAG, "cannot watch host network state", e);
        }
    }

    void stop() {
        if (!started || cm == null) return;
        started = false;
        try {
            cm.unregisterNetworkCallback(callback);
        } catch (RuntimeException ignored) {
        }
    }

    void onLinkConnected() {
        PanelLink l = link;
        if (l != null && haveState) {
            l.network(online, transport, flags);
        }
    }

    private void refresh(Network net) {
        if (cm == null) return;
        try {
            Network active = net != null ? net : cm.getActiveNetwork();
            NetworkCapabilities caps = active != null ? cm.getNetworkCapabilities(active) : null;
            applyCapabilities(caps);
            publishDnsServers(active != null ? cm.getLinkProperties(active) : null);
        } catch (RuntimeException e) {
            Log.w(TAG, "cannot read host network capabilities", e);
        }
    }

    private synchronized void publishDnsServers(LinkProperties lp) {
        boolean strictPrivateDns = Build.VERSION.SDK_INT >= 28
                && lp != null
                && lp.isPrivateDnsActive()
                && lp.getPrivateDnsServerName() != null;

        List<String> allDns = new ArrayList<>();
        Set<String> v4Dns = new LinkedHashSet<>();
        if (lp != null && !strictPrivateDns) {
            for (InetAddress addr : lp.getDnsServers()) {
                if (addr == null || addr.isLoopbackAddress()) continue;
                String host = addr.getHostAddress();
                if (host == null || host.isEmpty()) continue;
                allDns.add(host);
                if (addr instanceof Inet4Address) {
                    v4Dns.add(host);
                }
            }
        }
        v4Dns.add("223.5.5.5");
        v4Dns.add("119.29.29.29");
        v4Dns.add("8.8.8.8");

        StringBuilder netDnsSb = new StringBuilder();
        for (String s : allDns) netDnsSb.append(s).append('\n');
        String netDnsContent = netDnsSb.toString();

        StringBuilder guestDnsSb = new StringBuilder();
        StringBuilder resolvSb = new StringBuilder();
        for (String s : v4Dns) {
            guestDnsSb.append(s).append('\n');
            resolvSb.append("nameserver ").append(s).append('\n');
        }
        String guestDnsContent = guestDnsSb.toString();

        File home = appContext.getFilesDir();
        if (!netDnsContent.equals(lastNetworkDns)) {
            writeAtomic(new File(home, "network-dns"), netDnsContent);
            lastNetworkDns = netDnsContent;
        }
        File root = new File(home, "root");
        if (root.isDirectory() && !guestDnsContent.equals(lastGuestDns)) {
            writeAtomic(new File(root, "private/var/run/idroid-dns-servers"), guestDnsContent);
            writeAtomic(new File(root, "private/var/run/resolv.conf"), resolvSb.toString());
            lastGuestDns = guestDnsContent;
        }
    }

    private static void writeAtomic(File target, String content) {
        try {
            File parent = target.getParentFile();
            if (parent != null && !parent.isDirectory()) parent.mkdirs();
            File tmp = new File(target.getPath() + ".new");
            try (OutputStream out = new FileOutputStream(tmp)) {
                out.write(content.getBytes(StandardCharsets.UTF_8));
            }
            tmp.setReadable(true, false);
            tmp.renameTo(target);
        } catch (IOException e) {
            Log.w(TAG, "cannot write " + target.getName(), e);
        }
    }

    private void applyCapabilities(NetworkCapabilities caps) {
        boolean isOnline = false;
        int tr = TRANSPORT_NONE;
        int fl = 0;
        if (caps != null && (caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                || caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN))) {
            isOnline = true;
            if (caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) tr = TRANSPORT_WIFI;
            else if (caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) tr = TRANSPORT_CELLULAR;
            else if (caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) tr = TRANSPORT_ETHERNET;
            if (!caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED)
                    && !caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) {
                fl |= 1;
            }
        }
        if ((!isOnline || tr == TRANSPORT_NONE) && cm != null) {
            try {
                for (Network net : cm.getAllNetworks()) {
                    NetworkCapabilities nc = cm.getNetworkCapabilities(net);
                    if (nc == null) continue;
                    if (!nc.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)) continue;
                    if (nc.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) {
                        isOnline = true;
                        tr = TRANSPORT_WIFI;
                        break;
                    } else if (nc.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) {
                        isOnline = true;
                        tr = TRANSPORT_ETHERNET;
                        break;
                    } else if (nc.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) {
                        isOnline = true;
                        tr = TRANSPORT_CELLULAR;
                        if (!nc.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED)) fl |= 1;
                    }
                }
            } catch (RuntimeException ignored) {
            }
        }
        if (isOnline && tr == TRANSPORT_NONE) tr = TRANSPORT_WIFI;
        online = isOnline;
        transport = tr;
        flags = fl;
        haveState = true;
        PanelLink l = link;
        if (l != null) l.network(isOnline, tr, fl);
    }
}
