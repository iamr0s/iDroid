// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.content.SharedPreferences;
import android.os.IBinder;
import android.os.Parcel;
import android.os.Process;
import android.util.Log;

import java.util.concurrent.CopyOnWriteArraySet;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * App-side controller for the optional Root Wired USB Passthrough Bridge (ConfigFS + FunctionFS).
 *
 * <p>Default OFF. Requires {@code uid=0} (Direct Root or Shizuku Root); gracefully reports
 * {@code requires_root} when running in unprivileged or Shizuku ADB ({@code uid=2000}) mode.
 * Taking over the Android UDC disconnects wired ADB, so users are warned to enable wireless ADB.
 */
final class UsbBridge {
    private static final String TAG = "iDroidUsb";
    static final String PREFS_NAME = "usb_bridge";
    static final String KEY_ENABLED = "enabled";
    static final String KEY_MODE = "mode";

    interface Listener {
        void onStatusChanged(String statusText);
    }

    private static final CopyOnWriteArraySet<Listener> listeners = new CopyOnWriteArraySet<>();
    private static final ScheduledExecutorService monitor = Executors.newSingleThreadScheduledExecutor(r -> {
        Thread t = new Thread(r, "idroid-usb-monitor");
        t.setDaemon(true);
        return t;
    });
    private static final AtomicBoolean shutdownHookRegistered = new AtomicBoolean(false);
    private static final AtomicBoolean roleSwitchIssued = new AtomicBoolean(false);

    private static volatile IBinder activeRootBinder;
    private static volatile UsbMuxRelay activeRelay;
    private static volatile UsbIap2SocketRelay activeIap2Relay;
    private static volatile ScheduledFuture<?> monitorFuture;
    private static volatile String activeMode = UsbFunctionFsDescriptors.MODE_USBMUX;
    private static volatile String lastStatus = "off";
    private static volatile String activeMountDir;
    private static volatile boolean guestRunning;

    private UsbBridge() {}

    static boolean shouldAutoStart(boolean enabledPref, boolean isGuestRunning, boolean alreadyRunning) {
        return enabledPref && isGuestRunning && !alreadyRunning;
    }

    static String nextStatusWhenToggled(boolean enabled, boolean isGuestRunning) {
        if (!enabled) return "off";
        return isGuestRunning ? "arming" : "pending_guest";
    }

    static void addListener(Listener l) {
        if (l != null) listeners.add(l);
    }

    static void removeListener(Listener l) {
        if (l != null) listeners.remove(l);
    }

    static boolean isEnabled(Context ctx) {
        return prefs(ctx).getBoolean(KEY_ENABLED, false);
    }

    static boolean isRunning() {
        return activeRootBinder != null && !"off".equals(lastStatus) && !"pending_guest".equals(lastStatus);
    }

    static boolean isGuestRunning() {
        return guestRunning;
    }

    static String getMode(Context ctx) {
        String m = prefs(ctx).getString(KEY_MODE, UsbFunctionFsDescriptors.MODE_USBMUX);
        return UsbFunctionFsDescriptors.MODE_CARPLAY_IAP2.equals(m)
                ? UsbFunctionFsDescriptors.MODE_CARPLAY_IAP2
                : UsbFunctionFsDescriptors.MODE_USBMUX;
    }

    static void setMode(Context ctx, String mode) {
        String clean = UsbFunctionFsDescriptors.MODE_CARPLAY_IAP2.equals(mode)
                ? UsbFunctionFsDescriptors.MODE_CARPLAY_IAP2
                : UsbFunctionFsDescriptors.MODE_USBMUX;
        prefs(ctx).edit().putString(KEY_MODE, clean).apply();
        if (isEnabled(ctx) && (isRunning() || guestRunning)) {
            final Context appCtx = ctx.getApplicationContext();
            monitor.execute(() -> {
                stopBlocking();
                start(appCtx);
            });
        } else {
            notifyListeners(lastStatus);
        }
    }

    static void setEnabled(Context ctx, boolean enabled) {
        final Context appCtx = ctx.getApplicationContext();
        prefs(appCtx).edit().putBoolean(KEY_ENABLED, enabled).apply();
        if (!enabled) {
            monitor.execute(UsbBridge::stopBlocking);
            return;
        }
        if (guestRunning) {
            start(appCtx);
            return;
        }
        lastStatus = nextStatusWhenToggled(true, false);
        notifyListeners(lastStatus);
        // Probe whether an existing iOS guest is already serving its panel socket off-thread.
        monitor.execute(() -> {
            if (!isEnabled(appCtx)) return;
            boolean alive = Kernel.panelAnswers(appCtx);
            guestRunning = alive;
            if (shouldAutoStart(isEnabled(appCtx), alive, isRunning())) {
                start(appCtx);
            }
        });
    }

    static void onGuestReady(Context ctx) {
        final Context appCtx = ctx.getApplicationContext();
        guestRunning = true;
        if (shouldAutoStart(isEnabled(appCtx), true, isRunning())) {
            start(appCtx);
        }
    }

    static void onGuestStopped() {
        guestRunning = false;
        stopBlocking();
    }

    static String getLastStatus() {
        return lastStatus;
    }

    static String statusSummary(Context ctx) {
        if (!isEnabled(ctx)) {
            return ctx.getString(R.string.usb_bridge_status_off);
        }
        if ("pending_guest".equals(lastStatus) || ("off".equals(lastStatus) && !guestRunning)) {
            return ctx.getString(R.string.usb_bridge_status_pending);
        }
        if ("off".equals(lastStatus)) {
            return ctx.getString(R.string.usb_bridge_status_off);
        }
        String modeLabel = UsbFunctionFsDescriptors.MODE_CARPLAY_IAP2.equals(getMode(ctx))
                ? ctx.getString(R.string.usb_bridge_mode_carplay)
                : ctx.getString(R.string.usb_bridge_mode_usbmux);
        switch (lastStatus) {
            case "requires_root":
                return ctx.getString(R.string.usb_bridge_status_need_root);
            case "arming":
                return ctx.getString(R.string.usb_bridge_status_arming, modeLabel);
            case "waiting_host":
                return ctx.getString(R.string.usb_bridge_status_waiting, modeLabel);
            case "connected":
                return ctx.getString(R.string.usb_bridge_status_connected, modeLabel);
            case "carplay_armed":
                return ctx.getString(R.string.usb_bridge_status_carplay_armed);
            case "carplay_switched":
                return ctx.getString(R.string.usb_bridge_status_carplay_switched);
            default:
                if (lastStatus.startsWith("error:")) {
                    return ctx.getString(R.string.usb_bridge_status_error, lastStatus.substring(6));
                }
                return modeLabel;
        }
    }

    static void start(Context ctx) {
        final Context appCtx = ctx.getApplicationContext();
        final String mode = getMode(appCtx);
        activeMode = mode;
        roleSwitchIssued.set(false);
        registerShutdownHook();

        // Only fail fast in explicit Shizuku ADB mode; in AUTO mode let
        // obtainRootServerBinder() fall back to Direct Root (su).
        HostPrivilege.Tier tier = HostPrivilege.activeTier();
        if (tier == HostPrivilege.Tier.SHIZUKU_ADB
                && HostPrivilege.getMode(appCtx) == HostPrivilege.Mode.SHIZUKU) {
            lastStatus = "requires_root";
            Log.w(TAG, "USB bridge skipped: Shizuku running in ADB mode (uid=2000); requires uid=0");
            notifyListeners(lastStatus);
            return;
        }

        lastStatus = "arming";
        notifyListeners(lastStatus);

        HostPrivilege.obtainRootServerBinder(new HostPrivilege.RootBinderCallback() {
            @Override
            public void onReady(IBinder rootServerBinder) {
                activeRootBinder = rootServerBinder;
                monitor.execute(() -> {
                    String apkPath = appCtx.getApplicationInfo().sourceDir;
                    String res = transactUsb(rootServerBinder, PrivilegeRootServer.CODE_USB_ENABLE,
                            mode, apkPath, Process.myPid());
                    if (res == null || !res.startsWith("OK:")) {
                        if (res != null && res.contains("requires_root")) {
                            lastStatus = "requires_root";
                        } else {
                            lastStatus = "error:" + (res == null ? "no_response" : res);
                        }
                        Log.w(TAG, "USB bridge enable failed: " + res);
                        notifyListeners(lastStatus);
                        return;
                    }
                    // OK:<mode>:<dir>:<mount>
                    String[] parts = res.split(":", 4);
                    activeMountDir = (parts.length == 4) ? parts[3] : null;
                    lastStatus = UsbFunctionFsDescriptors.MODE_CARPLAY_IAP2.equals(mode)
                            ? "carplay_armed" : "waiting_host";
                    notifyListeners(lastStatus);
                    scheduleMonitor(rootServerBinder);
                });
            }

            @Override
            public void onError(String reason) {
                lastStatus = "requires_root";
                Log.w(TAG, "USB bridge root unavailable: " + reason);
                notifyListeners(lastStatus);
            }
        });
    }

    private static void scheduleMonitor(IBinder rootBinder) {
        if (monitorFuture != null) {
            monitorFuture.cancel(false);
            monitorFuture = null;
        }
        monitorFuture = monitor.scheduleWithFixedDelay(() -> {
            try {
                if (activeRootBinder != rootBinder || !rootBinder.isBinderAlive()) {
                    stopBlocking();
                    return;
                }
                String st = transactUsb(rootBinder, PrivilegeRootServer.CODE_USB_STATUS, null, null, 0);
                if (st == null || !st.startsWith("ACTIVE:")) return;

                boolean enabled = st.contains(":enabled=true");
                String relayState = "";
                int ri = st.indexOf(":relay=");
                if (ri >= 0) {
                    int end = st.indexOf(':', ri + 7);
                    relayState = end >= 0 ? st.substring(ri + 7, end) : st.substring(ri + 7);
                }
                if (UsbFunctionFsDescriptors.MODE_USBMUX.equals(activeMode)) {
                    String next = lastStatus;
                    if (!enabled) {
                        next = "waiting_host";
                    } else if ("connected".equals(relayState)) {
                        next = "connected";
                    } else if (relayState.startsWith("error")) {
                        next = "error:" + relayState;
                    } else {
                        next = "waiting_host";
                    }
                    if (!next.equals(lastStatus)) {
                        lastStatus = next;
                        notifyListeners(lastStatus);
                    }
                } else {
                    if (st.contains(":role=") && roleSwitchIssued.compareAndSet(false, true)) {
                        String sw = transactUsb(rootBinder, PrivilegeRootServer.CODE_USB_ROLE_NCM, null, null, 0);
                        Log.i(TAG, "Wired CarPlay 0x40/0x51 role-switch result: " + sw);
                        lastStatus = "carplay_switched";
                        notifyListeners(lastStatus);
                    }
                }
            } catch (Throwable t) {
                Log.w(TAG, "USB bridge monitor error: " + t.getMessage());
            }
        }, 300, 500, TimeUnit.MILLISECONDS);
    }

    private static void startMuxRelay(String mountDir) {
        try {
            UsbMuxRelay relay = new UsbMuxRelay(mountDir, (state, active, rx, tx) -> {
                if ("connected".equals(state)) {
                    lastStatus = "connected";
                } else if ("waiting_host".equals(state) || "stopped".equals(state)) {
                    lastStatus = "waiting_host";
                }
                notifyListeners(lastStatus);
            });
            relay.start();
            activeRelay = relay;
            Log.i(TAG, "usbmux relay started on " + mountDir);
        } catch (Throwable t) {
            Log.w(TAG, "Failed to start usbmux relay: " + t.getMessage());
        }
    }

    private static void startIap2Relay(String mountDir) {
        try {
            UsbIap2SocketRelay relay = new UsbIap2SocketRelay(mountDir, (state, rx, tx) -> {
                if ("client_connected".equals(state)) {
                    lastStatus = "carplay_armed";
                    notifyListeners(lastStatus);
                }
            });
            relay.start();
            activeIap2Relay = relay;
            Log.i(TAG, "iAP2 local socket relay started on " + mountDir + " -> @" + UsbIap2SocketRelay.SOCKET_NAME);
        } catch (Throwable t) {
            Log.w(TAG, "Failed to start iAP2 local socket relay: " + t.getMessage());
        }
    }

    private static void closeIap2Relay() {
        UsbIap2SocketRelay r = activeIap2Relay;
        activeIap2Relay = null;
        if (r != null) {
            try { r.close(); } catch (Throwable ignored) {}
        }
    }

    private static void closeRelay() {
        UsbMuxRelay r = activeRelay;
        activeRelay = null;
        if (r != null) {
            try { r.close(); } catch (Throwable ignored) {}
        }
    }

    static void stopBlocking() {
        if (monitorFuture != null) {
            monitorFuture.cancel(false);
            monitorFuture = null;
        }
        closeRelay();
        closeIap2Relay();
        activeMountDir = null;
        roleSwitchIssued.set(false);
        IBinder b = activeRootBinder;
        activeRootBinder = null;
        if (b != null && b.isBinderAlive()) {
            transactUsb(b, PrivilegeRootServer.CODE_USB_DISABLE, null, null, 0);
        }
        lastStatus = "off";
        notifyListeners(lastStatus);
    }

    private static String transactUsb(IBinder binder, int code, String arg1, String arg2, int intArg) {
        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            data.writeInterfaceToken(PrivilegeRootServer.DESCRIPTOR);
            if (code == PrivilegeRootServer.CODE_USB_ENABLE) {
                data.writeString(arg1);
                data.writeString(arg2);
                data.writeInt(intArg);
            }
            if (!binder.transact(code, data, reply, 0)) {
                return null;
            }
            reply.readException();
            return reply.readString();
        } catch (Throwable t) {
            Log.w(TAG, "USB bridge binder transact failed (code=" + code + "): " + t.getMessage());
            return null;
        } finally {
            data.recycle();
            reply.recycle();
        }
    }

    private static void registerShutdownHook() {
        if (shutdownHookRegistered.compareAndSet(false, true)) {
            Runtime.getRuntime().addShutdownHook(new Thread(() -> {
                try { stopBlocking(); } catch (Throwable ignored) {}
            }, "idroid-usb-shutdown"));
        }
    }

    private static void notifyListeners(String s) {
        for (Listener l : listeners) {
            try { l.onStatusChanged(s); } catch (Throwable ignored) {}
        }
    }

    private static SharedPreferences prefs(Context ctx) {
        return ctx.getApplicationContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
    }
}
