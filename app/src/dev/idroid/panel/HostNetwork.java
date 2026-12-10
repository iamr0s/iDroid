// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.util.Log;

/**
 * Bridges non-root Android network state (online/offline, Wi-Fi vs cellular vs ethernet,
 * metered/expensive) over {@link PanelLink} into ikernel's NECP path evaluator (bsd_net.cpp).
 */
final class HostNetwork {
    private static final String TAG = "iDroid";

    static final int TRANSPORT_NONE = 0;
    static final int TRANSPORT_WIFI = 1;
    static final int TRANSPORT_CELLULAR = 2;
    static final int TRANSPORT_ETHERNET = 3;

    private final ConnectivityManager cm;
    private volatile PanelLink link;
    private boolean started;

    private volatile boolean online;
    private volatile int transport = TRANSPORT_NONE;
    private volatile int flags;
    private volatile boolean haveState;

    private final ConnectivityManager.NetworkCallback callback = new ConnectivityManager.NetworkCallback() {
        @Override
        public void onAvailable(Network network) {
            refresh(network);
        }

        @Override
        public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
            applyCapabilities(caps);
        }

        @Override
        public void onLost(Network network) {
            refresh(null);
        }
    };

    HostNetwork(Context context) {
        this.cm = (ConnectivityManager) context.getApplicationContext().getSystemService(Context.CONNECTIVITY_SERVICE);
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
        } catch (RuntimeException e) {
            Log.w(TAG, "cannot read host network capabilities", e);
        }
    }

    private void applyCapabilities(NetworkCapabilities caps) {
        boolean isOnline = false;
        int tr = TRANSPORT_NONE;
        int fl = 0;
        if (caps != null && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)) {
            isOnline = true;
            if (caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) tr = TRANSPORT_WIFI;
            else if (caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) tr = TRANSPORT_CELLULAR;
            else if (caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) tr = TRANSPORT_ETHERNET;
            else tr = TRANSPORT_WIFI;
            if (!caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED)) fl |= 1;
        }
        online = isOnline;
        transport = tr;
        flags = fl;
        haveState = true;
        PanelLink l = link;
        if (l != null) l.network(isOnline, tr, fl);
    }
}
