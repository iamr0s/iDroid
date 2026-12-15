// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.annotation.SuppressLint;
import android.app.ContentProviderHolder;
import android.app.IActivityManager;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.IBluetoothManager;
import android.content.AttributionSource;
import android.content.ComponentName;
import android.content.ContentProviderNative;
import android.content.Context;
import android.content.IContentProvider;
import android.content.Intent;
import android.content.ServiceConnection;
import android.content.SharedPreferences;
import android.content.pm.IPackageManager;
import android.content.pm.PackageManager;
import android.net.wifi.IActionListener;
import android.net.wifi.IWifiManager;
import android.net.wifi.WifiConfiguration;
import android.net.wifi.WifiInfo;
import android.os.Binder;
import android.os.Build;
import android.os.Bundle;
import android.os.IBinder;
import android.os.IInterface;
import android.os.Parcel;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.os.RemoteException;
import android.util.Log;

import org.lsposed.hiddenapibypass.HiddenApiBypass;

import java.io.File;
import java.io.FileDescriptor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArraySet;
import java.util.concurrent.atomic.AtomicBoolean;

import rikka.shizuku.Shizuku;
import rikka.shizuku.ShizukuBinderWrapper;
import rikka.shizuku.SystemServiceHelper;

/**
 * Three-tier optional privilege backend:
 * <ul>
 *   <li>{@link Tier#DIRECT_ROOT}: Direct {@code su -> app_process} {@link PrivilegeRootServer}
 *       ({@code uid=0}, zero external app dependency).</li>
 *   <li>{@link Tier#SHIZUKU_ROOT} / {@link Tier#SHIZUKU_ADB}: In-process {@link ShizukuBinderWrapper}
 *       ({@code <0.5ms} IPC) plus {@code Shizuku.bindUserService} for {@code uid=0} kernel tasks.</li>
 *   <li>{@link Tier#NONE}: Standard unprivileged Android SDK fallback.</li>
 * </ul>
 */
@SuppressLint({"PrivateApi", "NewApi", "SoonBlockedPrivateApi", "BlockedPrivateApi", "DiscouragedPrivateApi"})
final class HostPrivilege {
    private static final String TAG = "iDroid";
    static final String PREFS_NAME = "privilege";
    static final String KEY_MODE = "mode";
    private static final String KEY_BT_MAC_CACHED = "bt_mac_cached";
    private static final String KEY_BT_MAC_OVERRIDE = "bt_mac_override";
    private static final String EXTRA_ATTRIBUTION_SOURCE = "EXTRA_PARAM_KEY_ATTRIBUTION_SOURCE";
    static final int REQUEST_CODE_SHIZUKU = 0x5348;

    enum Mode {
        OFF("off"),
        AUTO("auto"),
        SHIZUKU("shizuku"),
        ROOT("root");

        final String key;

        Mode(String key) {
            this.key = key;
        }

        static Mode fromKey(String k) {
            if (k == null) return AUTO;
            for (Mode m : values()) {
                if (m.key.equals(k)) return m;
            }
            return AUTO;
        }
    }

    enum Tier {
        NONE,
        SHIZUKU_ADB,
        SHIZUKU_ROOT,
        DIRECT_ROOT
    }

    interface Listener {
        void onPrivilegeChanged(Tier tier, String resolvedBtMac);
    }

    interface ConnectCallback {
        void onAccepted();
        void onFailure(int reason);
    }

    interface RootBinderCallback {
        void onReady(IBinder rootServerBinder);
        void onError(String reason);
    }

    private static final AtomicBoolean hiddenApiUnlocked = new AtomicBoolean(false);
    private static final AtomicBoolean initialized = new AtomicBoolean(false);
    private static final AtomicBoolean syncingPrivilege = new AtomicBoolean(false);
    private static final AtomicBoolean rootStarting = new AtomicBoolean(false);
    private static final AtomicBoolean shizukuUserSvcBinding = new AtomicBoolean(false);
    private static final AtomicBoolean shizukuAutoPrompted = new AtomicBoolean(false);
    private static final AtomicBoolean liveMacVerified = new AtomicBoolean(false);
    private static final ConcurrentHashMap<String, Method> methodCache = new ConcurrentHashMap<>();
    private static final ConcurrentHashMap<Integer, List<String>> cachedPackagesByUid = new ConcurrentHashMap<>();
    private static final CopyOnWriteArraySet<Listener> listeners = new CopyOnWriteArraySet<>();
    private static final CopyOnWriteArraySet<RootBinderCallback> pendingRootCallbacks = new CopyOnWriteArraySet<>();
    private static volatile Binder attrToken;

    private static volatile Context appContext;
    private static volatile Mode currentMode = Mode.AUTO;
    private static volatile String expectedToken = "";
    private static volatile IBinder directRootBinder;
    private static volatile java.lang.Process directRootProcess;
    private static volatile IBinder shizukuRootUserBinder;
    private static volatile String cachedBtMac = "";

    private static final Shizuku.OnBinderReceivedListener BINDER_RECEIVED = () -> {
        if (isShizukuGranted()) {
            onPrivilegeReady();
        } else {
            notifyListeners();
        }
    };

    private static final Shizuku.OnBinderDeadListener BINDER_DEAD = () -> {
        shizukuRootUserBinder = null;
        cachedPackagesByUid.clear();
        notifyListeners();
    };

    private static final Shizuku.OnRequestPermissionResultListener PERM_RESULT = (requestCode, grantResult) -> {
        if (grantResult == PackageManager.PERMISSION_GRANTED) {
            onPrivilegeReady();
            if (!pendingRootCallbacks.isEmpty()) {
                if (shizukuUid() == 0) {
                    bindShizukuRootUserService();
                } else if (currentMode == Mode.AUTO || currentMode == Mode.ROOT) {
                    ensureDirectRootAsync(null);
                } else {
                    failPendingRootCallbacks("shizuku_adb_not_root");
                }
            }
        } else {
            if (!pendingRootCallbacks.isEmpty()) {
                if (currentMode == Mode.AUTO || currentMode == Mode.ROOT) {
                    ensureDirectRootAsync(null);
                } else {
                    failPendingRootCallbacks("shizuku_permission_denied");
                }
            }
            notifyListeners();
        }
    };

    private HostPrivilege() { }

    static void unlockHiddenApis() {
        if (Build.VERSION.SDK_INT >= 28 && hiddenApiUnlocked.compareAndSet(false, true)) {
            try {
                HiddenApiBypass.addHiddenApiExemptions("");
            } catch (Throwable t) {
                Log.w(TAG, "HiddenApiBypass failed", t);
            }
        }
    }

    static void init(Context context) {
        if (context != null) {
            appContext = context.getApplicationContext();
        }
        unlockHiddenApis();
        loadPrefs(appContext);
        if (initialized.compareAndSet(false, true)) {
            try {
                Shizuku.addBinderReceivedListenerSticky(BINDER_RECEIVED);
                Shizuku.addBinderDeadListener(BINDER_DEAD);
                Shizuku.addRequestPermissionResultListener(PERM_RESULT);
            } catch (Throwable t) {
                Log.w(TAG, "shizuku listener registration failed", t);
            }
        }
        activateConfiguredBackend(false);
    }

    private static void loadPrefs(Context ctx) {
        if (ctx == null) return;
        try {
            SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
            currentMode = Mode.fromKey(sp.getString(KEY_MODE, Mode.AUTO.key));
            String ov = sp.getString(KEY_BT_MAC_OVERRIDE, "");
            if (isValidHardwareMac(ov)) {
                cachedBtMac = ov.trim().toUpperCase(Locale.US);
                return;
            }
            String cached = sp.getString(KEY_BT_MAC_CACHED, "");
            if (isValidHardwareMac(cached)) {
                cachedBtMac = cached.trim().toUpperCase(Locale.US);
            }
        } catch (Throwable ignored) {
        }
    }

    static Mode getMode(Context ctx) {
        if (ctx != null && appContext == null) {
            appContext = ctx.getApplicationContext();
            loadPrefs(appContext);
        }
        return currentMode;
    }

    static void setMode(Context ctx, Mode mode, boolean interactivePrompt) {
        if (mode == null) mode = Mode.AUTO;
        currentMode = mode;
        if (ctx != null) {
            appContext = ctx.getApplicationContext();
            ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                    .edit()
                    .putString(KEY_MODE, mode.key)
                    .apply();
        }
        if (mode == Mode.OFF || mode == Mode.SHIZUKU) {
            stopDirectRootDaemon();
        }
        shizukuAutoPrompted.set(false);
        cachedPackagesByUid.clear();
        activateConfiguredBackend(interactivePrompt);
        notifyListeners();
    }

    static void maybeAutoRequestShizuku() {
        Mode m = currentMode;
        if ((m == Mode.AUTO || m == Mode.SHIZUKU) && isShizukuRunning() && !isShizukuGranted()) {
            if (shizukuAutoPrompted.compareAndSet(false, true)) {
                try {
                    Shizuku.requestPermission(REQUEST_CODE_SHIZUKU);
                } catch (Throwable ignored) {
                }
            }
        }
    }

    static void activateConfiguredBackend(boolean interactivePrompt) {
        Mode m = currentMode;
        if (m == Mode.OFF) return;
        if (m == Mode.ROOT) {
            ensureDirectRootAsync(null);
            return;
        }
        if (m == Mode.SHIZUKU) {
            if (isShizukuGranted()) {
                onPrivilegeReady();
            } else if (interactivePrompt) {
                requestShizukuOrOpenManager(appContext);
            }
            return;
        }
        // Mode.AUTO: attach immediately if Shizuku or Direct Root is already live;
        // if interactivePrompt is requested and Shizuku isn't running, try su if present.
        if (isDirectRootAlive() || isShizukuGranted()) {
            onPrivilegeReady();
        } else if (interactivePrompt) {
            if (isShizukuRunning()) {
                requestShizukuOrOpenManager(appContext);
            } else if (hasSuBinary()) {
                ensureDirectRootAsync(null);
            }
        }
    }

    static boolean hasSuBinary() {
        String[] paths = {"/system/bin/su", "/system/xbin/su", "/sbin/su", "/debug_ramdisk/su"};
        for (String p : paths) {
            try {
                if (new File(p).exists()) return true;
            } catch (Throwable ignored) {
            }
        }
        return false;
    }

    static void addListener(Listener l) {
        if (l != null) listeners.add(l);
    }

    static void removeListener(Listener l) {
        if (l != null) listeners.remove(l);
    }

    static boolean isDirectRootAlive() {
        IBinder b = directRootBinder;
        return b != null && b.isBinderAlive() && b.pingBinder();
    }

    static boolean isShizukuRunning() {
        try {
            return Shizuku.pingBinder() && Shizuku.getVersion() >= 11;
        } catch (Throwable ignored) {
            return false;
        }
    }

    static boolean isShizukuGranted() {
        if (!isShizukuRunning()) return false;
        try {
            return Shizuku.checkSelfPermission() == PackageManager.PERMISSION_GRANTED;
        } catch (Throwable ignored) {
            return false;
        }
    }

    static int shizukuUid() {
        try {
            return Shizuku.getUid();
        } catch (Throwable ignored) {
            return 2000;
        }
    }

    static Tier activeTier() {
        Mode m = currentMode;
        if (m == Mode.OFF) return Tier.NONE;
        if (m == Mode.ROOT) {
            return isDirectRootAlive() ? Tier.DIRECT_ROOT : Tier.NONE;
        }
        if (m == Mode.SHIZUKU) {
            if (!isShizukuGranted()) return Tier.NONE;
            return shizukuUid() == 0 ? Tier.SHIZUKU_ROOT : Tier.SHIZUKU_ADB;
        }
        // Mode.AUTO: prefer active Direct Root first, then Shizuku.
        if (isDirectRootAlive()) return Tier.DIRECT_ROOT;
        if (isShizukuGranted()) {
            return shizukuUid() == 0 ? Tier.SHIZUKU_ROOT : Tier.SHIZUKU_ADB;
        }
        return Tier.NONE;
    }

    static boolean isAvailable() {
        return activeTier() != Tier.NONE;
    }

    static boolean hasRootCapability() {
        Tier t = activeTier();
        if (t == Tier.DIRECT_ROOT || t == Tier.SHIZUKU_ROOT) return true;
        if ((currentMode == Mode.AUTO || currentMode == Mode.SHIZUKU)
                && isShizukuRunning() && shizukuUid() == 0) {
            return true;
        }
        // KernelSU / APatch hide /system/bin/su from unprivileged File.exists() until invoked.
        return currentMode == Mode.ROOT || currentMode == Mode.AUTO;
    }

    static int effectiveUid() {
        Tier t = activeTier();
        switch (t) {
            case DIRECT_ROOT:
            case SHIZUKU_ROOT:
                return 0;
            case SHIZUKU_ADB:
                return shizukuUid();
            default:
                return Process.myUid();
        }
    }

    static int currentUserId() {
        return Process.myUid() / 100000;
    }

    static boolean verifyRootHandshakeToken(String candidate) {
        String exp = expectedToken;
        return exp != null && !exp.isEmpty() && exp.equals(candidate);
    }

    static void onDirectRootBinderReceived(IBinder server) {
        if (server == null) return;
        directRootBinder = server;
        rootStarting.set(false);
        try {
            server.linkToDeath(() -> {
                if (directRootBinder == server) {
                    directRootBinder = null;
                    cachedPackagesByUid.clear();
                    notifyListeners();
                }
            }, 0);
        } catch (RemoteException ignored) {
        }
        for (RootBinderCallback cb : pendingRootCallbacks) {
            pendingRootCallbacks.remove(cb);
            try {
                cb.onReady(server);
            } catch (Throwable ignored) {
            }
        }
        onPrivilegeReady();
    }

    static void ensureDirectRootAsync(RootBinderCallback callback) {
        if (isDirectRootAlive()) {
            if (callback != null) callback.onReady(directRootBinder);
            return;
        }
        Context ctx = appContext;
        if (ctx == null) {
            if (callback != null) callback.onError("no_context");
            return;
        }
        if (callback != null) pendingRootCallbacks.add(callback);
        if (!rootStarting.compareAndSet(false, true)) return;

        new Thread(() -> {
            try {
                String token = UUID.randomUUID().toString();
                expectedToken = token;
                String apkPath = ctx.getApplicationInfo().sourceDir;
                int userId = currentUserId();
                String cmd = "CLASSPATH='" + apkPath.replace("'", "'\\''") + "' "
                        + "/system/bin/app_process /system/bin --nice-name=idroid-priv "
                        + PrivilegeRootServer.class.getName() + " "
                        + PrivilegeBinderProvider.AUTHORITY + " " + userId + " " + token;
                java.lang.Process p = new ProcessBuilder("su", "-c", cmd)
                        .redirectErrorStream(true)
                        .start();
                directRootProcess = p;
                int exit = p.waitFor();
                if (!isDirectRootAlive()) {
                    failPendingRootCallbacks("su_exited_" + exit);
                }
            } catch (Throwable t) {
                Log.w(TAG, "Direct Root launch failed", t);
                failPendingRootCallbacks(t.getMessage() != null ? t.getMessage() : "su_failed");
            } finally {
                rootStarting.set(false);
            }
        }, "idroid-direct-root").start();
    }

    private static void failPendingRootCallbacks(String err) {
        for (RootBinderCallback cb : pendingRootCallbacks) {
            pendingRootCallbacks.remove(cb);
            try {
                cb.onError(err);
            } catch (Throwable ignored) {
            }
        }
    }

    private static void stopDirectRootDaemon() {
        IBinder b = directRootBinder;
        directRootBinder = null;
        if (b != null) {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                b.transact(PrivilegeRootServer.CODE_DESTROY, data, reply, 0);
            } catch (Throwable ignored) {
            } finally {
                reply.recycle();
                data.recycle();
            }
        }
        java.lang.Process p = directRootProcess;
        directRootProcess = null;
        if (p != null && p.isAlive()) {
            p.destroy();
        }
    }

    private static boolean bindShizukuRootUserService() {
        if (appContext == null) return false;
        if (!shizukuUserSvcBinding.compareAndSet(false, true)) return true;
        try {
            int ver = 1;
            try {
                ver = appContext.getPackageManager()
                        .getPackageInfo(appContext.getPackageName(), 0).versionCode;
            } catch (Throwable ignored) {
            }
            Shizuku.UserServiceArgs args = new Shizuku.UserServiceArgs(
                    new ComponentName(appContext.getPackageName(), PrivilegeRootServer.class.getName()))
                    .daemon(false)
                    .processNameSuffix("priv")
                    .version(ver);
            Shizuku.bindUserService(args, new ServiceConnection() {
                @Override
                public void onServiceConnected(ComponentName name, IBinder service) {
                    shizukuUserSvcBinding.set(false);
                    if (service != null && service.isBinderAlive()) {
                        shizukuRootUserBinder = service;
                        for (RootBinderCallback cb : pendingRootCallbacks) {
                            pendingRootCallbacks.remove(cb);
                            try { cb.onReady(service); } catch (Throwable ignored) { }
                        }
                    } else {
                        failPendingRootCallbacks("empty_shizuku_user_binder");
                    }
                }

                @Override
                public void onServiceDisconnected(ComponentName name) {
                    shizukuRootUserBinder = null;
                }
            });
            return true;
        } catch (Throwable err) {
            shizukuUserSvcBinding.set(false);
            Log.w(TAG, "Shizuku bindUserService failed, trying Direct Root if allowed", err);
            return false;
        }
    }

    /**
     * Asynchronously obtains a UID-0 {@link PrivilegeRootServer} {@link IBinder} via Direct Root
     * or Shizuku ROOT UserService (zero blocking loops, event-driven callback).
     */
    static void obtainRootServerBinder(RootBinderCallback callback) {
        if (callback == null) return;
        if (isDirectRootAlive()) {
            callback.onReady(directRootBinder);
            return;
        }
        IBinder shizukuUser = shizukuRootUserBinder;
        if (shizukuUser != null && shizukuUser.isBinderAlive() && shizukuUser.pingBinder()) {
            callback.onReady(shizukuUser);
            return;
        }
        if ((currentMode == Mode.AUTO || currentMode == Mode.SHIZUKU)
                && isShizukuRunning() && shizukuUid() == 0 && appContext != null) {
            if (isShizukuGranted()) {
                pendingRootCallbacks.add(callback);
                if (bindShizukuRootUserService()) return;
                pendingRootCallbacks.remove(callback);
            } else {
                pendingRootCallbacks.add(callback);
                try {
                    Shizuku.requestPermission(REQUEST_CODE_SHIZUKU);
                    return;
                } catch (Throwable ignored) {
                    pendingRootCallbacks.remove(callback);
                }
            }
        }
        if (currentMode == Mode.ROOT || currentMode == Mode.AUTO) {
            ensureDirectRootAsync(callback);
            return;
        }
        callback.onError("root_unavailable");
    }

    static boolean requestShizukuOrOpenManager(Context context) {
        if (isShizukuRunning() && !isShizukuGranted()) {
            try {
                Shizuku.requestPermission(REQUEST_CODE_SHIZUKU);
                return true;
            } catch (Throwable ignored) {
            }
        }
        if (context != null) {
            try {
                Intent launch = context.getPackageManager().getLaunchIntentForPackage("moe.shizuku.privileged.api");
                if (launch != null) {
                    launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                    context.startActivity(launch);
                    return true;
                }
            } catch (Throwable ignored) {
            }
        }
        return false;
    }

    private static void onPrivilegeReady() {
        if (!syncingPrivilege.compareAndSet(false, true)) return;
        new Thread(() -> {
            try {
                ensurePowerSaveWhitelist();
                grantRuntimePermissions(appContext);
                resolveBluetoothMac(appContext);
                WifiLink.refresh();
                HostBluetooth.refreshFromHost();
                notifyListeners();
            } finally {
                syncingPrivilege.set(false);
            }
        }, "priv-sync").start();
    }

    static void grantRuntimePermissions(Context ctx) {
        Context c = ctx != null ? ctx.getApplicationContext() : appContext;
        if (c == null || !isAvailable()) return;
        String pkg = c.getPackageName();
        int userId = currentUserId();
        String[] perms = {
                "android.permission.ACCESS_FINE_LOCATION",
                "android.permission.ACCESS_COARSE_LOCATION",
                "android.permission.NEARBY_WIFI_DEVICES",
                "android.permission.BLUETOOTH_CONNECT",
                "android.permission.BLUETOOTH_SCAN",
                "android.permission.BLUETOOTH_ADVERTISE",
                "android.permission.RECORD_AUDIO",
                "android.permission.POST_NOTIFICATIONS",
        };
        Object permMgr = null;
        try {
            IBinder pmgrRaw = wrapService("permissionmgr");
            if (pmgrRaw != null) {
                Class<?> stub = Class.forName("android.permission.IPermissionManager$Stub");
                Method asIface = findMethod(stub, "asInterface", IBinder.class);
                if (asIface != null) permMgr = asIface.invoke(null, pmgrRaw);
            }
        } catch (Throwable ignored) {
        }
        android.content.pm.IPackageManager pkgMgr = null;
        try {
            IBinder pb = wrapService("package");
            if (pb != null) pkgMgr = android.content.pm.IPackageManager.Stub.asInterface(pb);
        } catch (Throwable ignored) {
        }
        for (String perm : perms) {
            try {
                if (c.checkSelfPermission(perm) == PackageManager.PERMISSION_GRANTED) continue;
            } catch (Throwable ignored) {
            }
            boolean done = false;
            if (permMgr != null) {
                try {
                    Method m4 = findMethod(permMgr.getClass(), "grantRuntimePermission",
                            String.class, String.class, String.class, int.class);
                    if (m4 != null) {
                        m4.invoke(permMgr, pkg, perm, "default:0", userId);
                        done = true;
                    } else {
                        Method m3 = findMethod(permMgr.getClass(), "grantRuntimePermission",
                                String.class, String.class, int.class);
                        if (m3 != null) {
                            m3.invoke(permMgr, pkg, perm, userId);
                            done = true;
                        }
                    }
                } catch (Throwable ignored) {
                }
            }
            if (!done && pkgMgr != null) {
                try {
                    pkgMgr.grantRuntimePermission(pkg, perm, userId);
                } catch (Throwable ignored) {
                }
            }
        }
    }

    private static void notifyListeners() {
        Tier t = activeTier();
        String mac = cachedBtMac;
        for (Listener l : listeners) {
            try {
                l.onPrivilegeChanged(t, mac);
            } catch (Throwable ignored) {
            }
        }
    }

    /**
     * Extends {@link Binder} so Android 13-17 AIDL Stub.Proxy calls to {@code Parcel.obtain(asBinder())}
     * pass a genuine native Binder object while routing transactions through either Direct Root
     * {@link PrivilegeRootServer} or {@link ShizukuBinderWrapper}.
     */
    private static final class NativeSafePrivilegeBinder extends Binder {
        private final IBinder raw;
        private final IBinder rootServer;
        private final ShizukuBinderWrapper shizukuDelegate;

        NativeSafePrivilegeBinder(IBinder raw, IBinder rootServer) {
            super();
            this.raw = raw;
            this.rootServer = rootServer;
            this.shizukuDelegate = rootServer == null ? new ShizukuBinderWrapper(raw) : null;
        }

        @Override
        protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
            if (rootServer != null) {
                Parcel forward = Parcel.obtain();
                try {
                    forward.writeInterfaceToken(PrivilegeRootServer.DESCRIPTOR);
                    forward.writeStrongBinder(raw);
                    forward.writeInt(code);
                    forward.writeInt(flags);
                    if (data != null && data.dataSize() > 0) {
                        forward.appendFrom(data, 0, data.dataSize());
                    }
                    return rootServer.transact(PrivilegeRootServer.CODE_TRANSACT_REMOTE, forward, reply, 0);
                } finally {
                    forward.recycle();
                }
            }
            return shizukuDelegate.transact(code, data, reply, flags);
        }

        @Override
        public String getInterfaceDescriptor() {
            try {
                return raw.getInterfaceDescriptor();
            } catch (RemoteException e) {
                return "";
            }
        }

        @Override
        public boolean pingBinder() {
            return rootServer != null ? (rootServer.pingBinder() && raw.pingBinder()) : shizukuDelegate.pingBinder();
        }

        @Override
        public boolean isBinderAlive() {
            return rootServer != null ? (rootServer.isBinderAlive() && raw.isBinderAlive()) : shizukuDelegate.isBinderAlive();
        }

        @Override
        public IInterface queryLocalInterface(String descriptor) {
            return null;
        }

        @Override
        public void dump(FileDescriptor fd, String[] args) {
            try {
                raw.dump(fd, args);
            } catch (RemoteException ignored) {
            }
        }

        @Override
        public void dumpAsync(FileDescriptor fd, String[] args) {
            try {
                raw.dumpAsync(fd, args);
            } catch (RemoteException ignored) {
            }
        }
    }

    static IBinder wrapBinder(IBinder raw) {
        if (raw == null || raw instanceof NativeSafePrivilegeBinder) return raw;
        Tier t = activeTier();
        if (t == Tier.DIRECT_ROOT) {
            IBinder rb = directRootBinder;
            return rb != null ? new NativeSafePrivilegeBinder(raw, rb) : null;
        }
        if (t == Tier.SHIZUKU_ROOT || t == Tier.SHIZUKU_ADB) {
            return new NativeSafePrivilegeBinder(raw, null);
        }
        return null;
    }

    static IBinder wrapService(String name) {
        if (!isAvailable()) return null;
        unlockHiddenApis();
        try {
            IBinder raw = SystemServiceHelper.getSystemService(name);
            if (raw == null) raw = android.os.ServiceManager.getService(name);
            return wrapBinder(raw);
        } catch (Throwable ignored) {
            return null;
        }
    }

    static boolean isValidHardwareMac(String candidate) {
        if (candidate == null) return false;
        String s = candidate.trim().toUpperCase(Locale.US);
        if (s.length() != 17) return false;
        for (int i = 0; i < 17; i++) {
            char c = s.charAt(i);
            if ((i % 3) == 2) {
                if (c != ':') return false;
            } else {
                boolean hex = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
                if (!hex) return false;
            }
        }
        return !"00:00:00:00:00:00".equals(s)
                && !"02:00:00:00:00:00".equals(s)
                && !"02:00:00:00:00:01".equals(s)
                && !"02:00:00:00:00:02".equals(s);
    }

    static String getCachedBluetoothMac() {
        return cachedBtMac;
    }

    /**
     * Non-blocking 0ms Bluetooth MAC lookup from SharedPreferences / memory cache; kicks off
     * an asynchronous live Binder refresh if not yet verified in this process.
     */
    static String peekFastBluetoothMac(Context ctx) {
        Context c = ctx != null ? ctx.getApplicationContext() : appContext;
        if (c != null && appContext == null) appContext = c;
        loadPrefs(c);
        String ov = getBluetoothMacOverride(c);
        if (!ov.isEmpty()) {
            cachedBtMac = ov;
            return ov;
        }
        if (!liveMacVerified.get() && isAvailable()) {
            final Context app = c;
            Thread t = new Thread(() -> resolveBluetoothMac(app, null), "bt-mac-warm");
            t.setDaemon(true);
            t.start();
        }
        return cachedBtMac;
    }

    static String getBluetoothMacOverride(Context ctx) {
        Context c = ctx != null ? ctx.getApplicationContext() : appContext;
        if (c == null) return "";
        try {
            String ov = c.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                    .getString(KEY_BT_MAC_OVERRIDE, "");
            return isValidHardwareMac(ov) ? ov.trim().toUpperCase(Locale.US) : "";
        } catch (Throwable ignored) {
            return "";
        }
    }

    static boolean setBluetoothMacOverride(Context ctx, String rawMac) {
        Context c = ctx != null ? ctx.getApplicationContext() : appContext;
        if (c == null) return false;
        appContext = c;
        String trimmed = rawMac != null ? rawMac.trim().toUpperCase(Locale.US) : "";
        if (!trimmed.isEmpty() && !isValidHardwareMac(trimmed)) {
            return false;
        }
        c.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .edit()
                .putString(KEY_BT_MAC_OVERRIDE, trimmed)
                .apply();
        if (!trimmed.isEmpty()) {
            cachedBtMac = trimmed;
            notifyListeners();
        } else {
            cachedBtMac = "";
            liveMacVerified.set(false);
            loadPrefs(c);
            resolveBluetoothMac(c, null);
            notifyListeners();
        }
        return true;
    }

    static String resolveBluetoothMac(Context ctx) {
        return resolveBluetoothMac(ctx, null);
    }

    @SuppressLint("MissingPermission")
    static String resolveBluetoothMac(Context ctx, BluetoothAdapter adapter) {
        Context c = ctx != null ? ctx.getApplicationContext() : appContext;
        if (c != null && appContext == null) appContext = c;
        loadPrefs(c);
        String override = getBluetoothMacOverride(c);
        if (!override.isEmpty()) {
            cachedBtMac = override;
            return override;
        }
        if (liveMacVerified.get() && isValidHardwareMac(cachedBtMac)) {
            return cachedBtMac;
        }
        if (isAvailable()) {
            String live = readBluetoothMacFromBinder();
            if (isValidHardwareMac(live)) {
                String norm = live.trim().toUpperCase(Locale.US);
                boolean changed = !norm.equals(cachedBtMac);
                cachedBtMac = norm;
                liveMacVerified.set(true);
                if (c != null) {
                    try {
                        c.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                                .edit()
                                .putString(KEY_BT_MAC_CACHED, norm)
                                .apply();
                    } catch (Throwable ignored) {
                    }
                }
                if (changed) notifyListeners();
                return norm;
            }
        }
        if (adapter != null) {
            try {
                String sdkAddr = adapter.getAddress();
                if (isValidHardwareMac(sdkAddr)) {
                    String norm = sdkAddr.trim().toUpperCase(Locale.US);
                    cachedBtMac = norm;
                    return norm;
                }
            } catch (Throwable ignored) {
            }
        }
        return cachedBtMac;
    }

    static List<String> candidateCallingPackages(int callerUid, IBinder pkgMgrBinder) {
        List<String> cached = cachedPackagesByUid.get(callerUid);
        if (cached != null && !cached.isEmpty()) return cached;
        LinkedHashSet<String> set = new LinkedHashSet<>();
        boolean resolvedFromPm = false;
        if (pkgMgrBinder != null) {
            try {
                IPackageManager pm = IPackageManager.Stub.asInterface(pkgMgrBinder);
                if (pm != null) {
                    String[] pkgs = pm.getPackagesForUid(callerUid);
                    if (pkgs != null) {
                        for (String p : pkgs) {
                            if (p != null && !p.trim().isEmpty()) {
                                set.add(p.trim());
                                resolvedFromPm = true;
                            }
                        }
                    }
                }
            } catch (Throwable ignored) {
            }
        }
        if (callerUid == 0) {
            set.add("root");
            set.add("android");
        }
        set.add("com.android.shell");
        List<String> out = new ArrayList<>(set);
        if (resolvedFromPm) {
            cachedPackagesByUid.put(callerUid, out);
        }
        return out;
    }

    @SuppressWarnings("unchecked")
    private static List<Field> getInstanceFieldsSafe(Class<?> cls) {
        if (Build.VERSION.SDK_INT >= 28) {
            try {
                List<Field> fields = (List<Field>) (List<?>) HiddenApiBypass.getInstanceFields(cls);
                if (fields != null && !fields.isEmpty()) return fields;
            } catch (Throwable ignored) {
            }
        }
        List<Field> fallback = new ArrayList<>();
        for (Field f : cls.getDeclaredFields()) fallback.add(f);
        return fallback;
    }

    private static Binder attrToken() {
        Binder b = attrToken;
        if (b == null) {
            b = new Binder();
            attrToken = b;
        }
        return b;
    }

    private static void setTokenOnAttributionState(Object state) {
        if (state == null) return;
        for (Field tf : getInstanceFieldsSafe(state.getClass())) {
            if ("token".equals(tf.getName()) && IBinder.class.isAssignableFrom(tf.getType())) {
                try {
                    tf.setAccessible(true);
                    tf.set(state, attrToken());
                    return;
                } catch (Throwable ignored) {
                }
            }
        }
    }

    @SuppressLint("NewApi")
    private static AttributionSource attachNativeBinderToken(AttributionSource src) {
        if (src == null) return null;
        if (Build.VERSION.SDK_INT >= 28) {
            try {
                Object out = HiddenApiBypass.invoke(AttributionSource.class, src, "withToken", attrToken());
                if (out instanceof AttributionSource) return (AttributionSource) out;
            } catch (Throwable ignored) {
            }
        }
        for (Class<?> paramType : new Class<?>[]{IBinder.class, Binder.class}) {
            Method wt = findMethod(AttributionSource.class, "withToken", paramType);
            if (wt != null) {
                try {
                    Object out = wt.invoke(src, attrToken());
                    if (out instanceof AttributionSource) return (AttributionSource) out;
                } catch (Throwable ignored) {
                }
            }
        }
        for (Field f : getInstanceFieldsSafe(AttributionSource.class)) {
            if ("mAttributionSourceState".equals(f.getName())
                    || f.getType().getName().endsWith("AttributionSourceState")) {
                try {
                    f.setAccessible(true);
                    setTokenOnAttributionState(f.get(src));
                    break;
                } catch (Throwable ignored) {
                }
            }
        }
        return src;
    }

    private static void preattachNativeTokenToBuilder(AttributionSource.Builder builder) {
        if (builder == null) return;
        for (Field f : getInstanceFieldsSafe(builder.getClass())) {
            try {
                f.setAccessible(true);
                Object state = f.get(builder);
                if (state != null && state.getClass().getName().endsWith("AttributionSourceState")) {
                    setTokenOnAttributionState(state);
                    return;
                }
            } catch (Throwable ignored) {
            }
        }
    }

    @SuppressLint("NewApi")
    static List<AttributionSource> buildAttributionSources(int callerUid, IBinder pkgMgrBinder) {
        List<AttributionSource> list = new ArrayList<>();
        if (Build.VERSION.SDK_INT < 31) return list;
        int effUid = callerUid >= 0 ? callerUid : Process.myUid();
        for (String pkg : candidateCallingPackages(effUid, pkgMgrBinder)) {
            try {
                AttributionSource.Builder b = new AttributionSource.Builder(effUid);
                if (pkg != null && !pkg.isEmpty()) b.setPackageName(pkg);
                if (Build.VERSION.SDK_INT >= 34) {
                    b.setPid(-1 /* Process.INVALID_PID */);
                }
                preattachNativeTokenToBuilder(b);
                list.add(attachNativeBinderToken(b.build()));
            } catch (Throwable ignored) {
            }
        }
        return list;
    }

    static Method findMethod(Class<?> cls, String name, Class<?>... params) {
        StringBuilder sb = new StringBuilder(cls.getName()).append('#').append(name).append('(');
        for (int i = 0; i < params.length; i++) {
            if (i > 0) sb.append(',');
            sb.append(params[i].getName());
        }
        String key = sb.append(')').toString();
        Method cached = methodCache.get(key);
        if (cached != null) return cached;
        try {
            Method m = cls.getMethod(name, params);
            m.setAccessible(true);
            methodCache.put(key, m);
            return m;
        } catch (Throwable ignored) {
        }
        try {
            Method m = cls.getDeclaredMethod(name, params);
            m.setAccessible(true);
            methodCache.put(key, m);
            return m;
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static String readBluetoothMacFromSettingsProvider(int callerUid, int userId, IBinder pkgBinder) {
        IBinder amBinder = wrapService("activity");
        if (amBinder == null) return null;
        IActivityManager am = null;
        Binder token = new Binder();
        try {
            am = IActivityManager.Stub.asInterface(amBinder);
            if (am != null) {
                ContentProviderHolder holder = null;
                try {
                    holder = am.getContentProviderExternal("settings", userId, token, "*settings*");
                } catch (Throwable t) {
                    Method m3 = findMethod(am.getClass(), "getContentProviderExternal",
                            String.class, int.class, IBinder.class);
                    if (m3 != null) holder = (ContentProviderHolder) m3.invoke(am, "settings", userId, token);
                }
                if (holder != null) {
                    IBinder rawProv = null;
                    try {
                        if (holder.provider != null) rawProv = holder.provider.asBinder();
                    } catch (Throwable t) {
                        Field f = holder.getClass().getField("provider");
                        Object pObj = f.get(holder);
                        if (pObj instanceof IInterface) rawProv = ((IInterface) pObj).asBinder();
                    }
                    if (rawProv != null) {
                        IContentProvider prov = ContentProviderNative.asInterface(wrapBinder(rawProv));
                        if (prov != null) {
                            Bundle extras = new Bundle();
                            if (Build.VERSION.SDK_INT >= 31) {
                                for (AttributionSource attr : buildAttributionSources(callerUid, pkgBinder)) {
                                    try {
                                        Bundle rep = prov.call(attr, "settings", "GET_secure", "bluetooth_address", extras);
                                        String v = rep != null ? rep.getString("value") : null;
                                        if (isValidHardwareMac(v)) return v.trim().toUpperCase(Locale.US);
                                    } catch (Throwable ignored) {
                                    }
                                }
                            }
                            for (String pkg : candidateCallingPackages(callerUid, pkgBinder)) {
                                try {
                                    Bundle rep = (Build.VERSION.SDK_INT >= 29)
                                            ? prov.call(pkg, "settings", "GET_secure", "bluetooth_address", extras)
                                            : prov.call(pkg, "GET_secure", "bluetooth_address", extras);
                                    String v = rep != null ? rep.getString("value") : null;
                                    if (isValidHardwareMac(v)) return v.trim().toUpperCase(Locale.US);
                                } catch (Throwable ignored) {
                                }
                            }
                        }
                    }
                }
            }
        } catch (Throwable ignored) {
        } finally {
            if (am != null) {
                try { am.removeContentProviderExternal("*settings*", token); } catch (Throwable ignored) { }
            }
        }
        return null;
    }

    private static String readBluetoothMacFromBtManager(int callerUid, IBinder pkgBinder) {
        IBinder btBinder = wrapService("bluetooth_manager");
        if (btBinder == null) return null;
        try {
            IBluetoothManager btSvc = IBluetoothManager.Stub.asInterface(btBinder);
            if (btSvc != null) {
                if (Build.VERSION.SDK_INT >= 31) {
                    for (AttributionSource attr : buildAttributionSources(callerUid, pkgBinder)) {
                        try {
                            String addr = btSvc.getAddress(attr);
                            if (isValidHardwareMac(addr)) return addr.trim().toUpperCase(Locale.US);
                        } catch (Throwable t1) {
                            Method m = findMethod(btSvc.getClass(), "getAddress", AttributionSource.class);
                            if (m != null) {
                                Object r = m.invoke(btSvc, attr);
                                if (r instanceof String && isValidHardwareMac((String) r)) {
                                    return ((String) r).trim().toUpperCase(Locale.US);
                                }
                            }
                        }
                    }
                }
                try {
                    String addr = btSvc.getAddress();
                    if (isValidHardwareMac(addr)) return addr.trim().toUpperCase(Locale.US);
                } catch (Throwable ignored) {
                }
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private static String readBluetoothMacFromBinder() {
        int callerUid = effectiveUid();
        int userId = currentUserId();
        IBinder pkgBinder = wrapService("package");
        if (callerUid != 0 && callerUid != 1000) {
            String fromSettings = readBluetoothMacFromSettingsProvider(callerUid, userId, pkgBinder);
            if (isValidHardwareMac(fromSettings)) return fromSettings;
            return readBluetoothMacFromBtManager(callerUid, pkgBinder);
        }
        String fromBt = readBluetoothMacFromBtManager(callerUid, pkgBinder);
        if (isValidHardwareMac(fromBt)) return fromBt;
        return readBluetoothMacFromSettingsProvider(callerUid, userId, pkgBinder);
    }

    private static void ensurePowerSaveWhitelist() {
        if (!isAvailable() || appContext == null) return;
        try {
            IBinder raw = wrapService("deviceidle");
            if (raw == null) return;
            android.os.IDeviceIdleController svc = android.os.IDeviceIdleController.Stub.asInterface(raw);
            if (svc != null) svc.addPowerSaveWhitelistApp(appContext.getPackageName());
        } catch (Throwable ignored) {
        }
    }

    // ---- Privileged Wi-Fi Control Plane (100% Event-Driven, Zero Latch Polling) ----

    static boolean setWifiEnabled(boolean enable) {
        IBinder wb = wrapService(Context.WIFI_SERVICE);
        if (wb == null) return false;
        try {
            IWifiManager svc = IWifiManager.Stub.asInterface(wb);
            if (svc == null) return false;
            IBinder pb = wrapService("package");
            for (String pkg : candidateCallingPackages(effectiveUid(), pb)) {
                try {
                    if (svc.setWifiEnabled(pkg, enable)) return true;
                } catch (Throwable t) {
                    Method m = findMethod(svc.getClass(), "setWifiEnabled", String.class, boolean.class);
                    if (m != null && Boolean.TRUE.equals(m.invoke(svc, pkg, enable))) return true;
                }
            }
        } catch (Throwable ignored) {
        }
        return false;
    }

    static boolean startWifiScan() {
        IBinder wb = wrapService(Context.WIFI_SERVICE);
        if (wb == null) return false;
        try {
            IWifiManager svc = IWifiManager.Stub.asInterface(wb);
            if (svc == null) return false;
            IBinder pb = wrapService("package");
            for (String pkg : candidateCallingPackages(effectiveUid(), pb)) {
                try {
                    boolean ok = (Build.VERSION.SDK_INT >= 30)
                            ? svc.startScan(pkg, null)
                            : svc.startScan(pkg);
                    if (ok) return true;
                } catch (Throwable t) {
                    try {
                        if (svc.startScan(pkg)) return true;
                    } catch (Throwable ignored) {
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return false;
    }

    @SuppressWarnings("unchecked")
    static List<android.net.wifi.ScanResult> getPrivilegedWifiScanResults() {
        IBinder wb = wrapService(Context.WIFI_SERVICE);
        if (wb == null) return null;
        try {
            IWifiManager svc = IWifiManager.Stub.asInterface(wb);
            if (svc == null) return null;
            IBinder pb = wrapService("package");
            Method m2 = findMethod(svc.getClass(), "getScanResults", String.class, String.class);
            Method m2b = findMethod(svc.getClass(), "getScanResults", String.class, Bundle.class);
            Method m1 = findMethod(svc.getClass(), "getScanResults", String.class);
            for (String pkg : candidateCallingPackages(effectiveUid(), pb)) {
                Object res = null;
                try {
                    if (m2 != null) res = m2.invoke(svc, pkg, null);
                    else if (m2b != null) res = m2b.invoke(svc, pkg, null);
                    else if (m1 != null) res = m1.invoke(svc, pkg);
                } catch (Throwable ignored) {
                    try {
                        if (m1 != null) res = m1.invoke(svc, pkg);
                    } catch (Throwable ignored2) {
                    }
                }
                if (res instanceof List) {
                    return (List<android.net.wifi.ScanResult>) res;
                }
                if (res != null) {
                    Method getList = findMethod(res.getClass(), "getList");
                    if (getList != null) {
                        Object list = getList.invoke(res);
                        if (list instanceof List) return (List<android.net.wifi.ScanResult>) list;
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    static WifiInfo getPrivilegedConnectionInfo() {
        IBinder wb = wrapService(Context.WIFI_SERVICE);
        if (wb == null) return null;
        try {
            IWifiManager svc = IWifiManager.Stub.asInterface(wb);
            if (svc == null) return null;
            IBinder pb = wrapService("package");
            for (String pkg : candidateCallingPackages(effectiveUid(), pb)) {
                try {
                    WifiInfo info = (Build.VERSION.SDK_INT >= 30)
                            ? svc.getConnectionInfo(pkg, null)
                            : svc.getConnectionInfo(pkg);
                    if (info != null) return info;
                } catch (Throwable t) {
                    try {
                        WifiInfo info = svc.getConnectionInfo(pkg);
                        if (info != null) return info;
                    } catch (Throwable ignored) {
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    static void disableWifiAutojoin(int netId) {
        if (netId < 0 || Build.VERSION.SDK_INT < 30) return;
        IBinder wb = wrapService(Context.WIFI_SERVICE);
        if (wb == null) return;
        try {
            IWifiManager svc = IWifiManager.Stub.asInterface(wb);
            if (svc == null) return;
            try {
                svc.allowAutojoin(netId, false);
            } catch (Throwable t) {
                Method m = findMethod(svc.getClass(), "allowAutojoin", int.class, boolean.class);
                if (m != null) m.invoke(svc, netId, false);
            }
        } catch (Throwable ignored) {
        }
    }

    static boolean disconnectWifi(Context ctx) {
        IBinder wb = wrapService(Context.WIFI_SERVICE);
        if (wb != null) {
            try {
                IWifiManager svc = IWifiManager.Stub.asInterface(wb);
                if (svc != null) {
                    IBinder pb = wrapService("package");
                    for (String pkg : candidateCallingPackages(effectiveUid(), pb)) {
                        try {
                            if (svc.disconnect(pkg)) return true;
                        } catch (Throwable t) {
                            Method m = findMethod(svc.getClass(), "disconnect", String.class);
                            if (m != null && isSuccessReturn(m.invoke(svc, pkg))) return true;
                        }
                    }
                }
            } catch (Throwable ignored) {
            }
        }
        Context c = ctx != null ? ctx.getApplicationContext() : appContext;
        if (c != null) {
            android.net.wifi.WifiManager wm = c.getSystemService(android.net.wifi.WifiManager.class);
            if (wm != null) {
                try {
                    return wm.disconnect();
                } catch (Throwable ignored) {
                }
            }
        }
        return false;
    }

    private static boolean isHex64(String s) {
        if (s == null || s.length() != 64) return false;
        for (int i = 0; i < 64; i++) {
            char c = s.charAt(i);
            boolean hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!hex) return false;
        }
        return true;
    }

    @SuppressWarnings("deprecation")
    private static WifiConfiguration buildWifiConfiguration(String ssid, String psk, boolean rawHexPmk,
                                                            boolean pureSae, boolean hidden, boolean allowAutojoin) {
        WifiConfiguration cfg = new WifiConfiguration();
        cfg.SSID = "\"" + ssid + "\"";
        cfg.hiddenSSID = hidden;
        try {
            cfg.getClass().getField("allowAutojoin").setBoolean(cfg, allowAutojoin);
        } catch (Throwable ignored) {
        }
        boolean hexPmk = rawHexPmk || isHex64(psk);
        if (psk == null || psk.isEmpty()) {
            boolean applied = false;
            if (Build.VERSION.SDK_INT >= 30) {
                try {
                    cfg.setSecurityParams(WifiConfiguration.SECURITY_TYPE_OPEN);
                    applied = true;
                } catch (Throwable ignored) {
                }
            }
            if (!applied) cfg.allowedKeyManagement.set(WifiConfiguration.KeyMgmt.NONE);
        } else if (pureSae && !hexPmk) {
            cfg.preSharedKey = "\"" + psk + "\"";
            boolean applied = false;
            if (Build.VERSION.SDK_INT >= 30) {
                try {
                    cfg.setSecurityParams(WifiConfiguration.SECURITY_TYPE_SAE);
                    applied = true;
                } catch (Throwable ignored) {
                }
            }
            if (!applied) {
                cfg.allowedKeyManagement.set(8 /* KeyMgmt.SAE */);
                try { cfg.getClass().getField("requirePMF").setBoolean(cfg, true); } catch (Throwable ignored) { }
            }
        } else {
            // Unquoted 64-hex-char preSharedKey (from iOS wifid's 32-byte PBKDF2-SHA1 PMK)
            // routes SupplicantStaNetworkHalAidlImpl.saveWifiConfiguration directly to
            // ISupplicantStaNetwork.setPsk(byte[32]) instead of setPskPassphrase.
            cfg.preSharedKey = hexPmk ? psk : ("\"" + psk + "\"");
            boolean applied = false;
            if (Build.VERSION.SDK_INT >= 30) {
                try {
                    cfg.setSecurityParams(WifiConfiguration.SECURITY_TYPE_PSK);
                    applied = true;
                    // On Android 13+ (including HyperOS), WifiConfigurationUtil.addPskUpgradableSecurityTypeIfNecessary
                    // checks !cfg.isSecurityType(SAE) (which ignores SecurityParams.isEnabled()) and auto-adds an
                    // enabled SAE auto-upgrade entry (wpa3-sae^). For 64-hex raw PMKs (valid only for WPA-PSK in
                    // SupplicantStaNetworkHalAidlImpl) and WPA2/WPA3 transition APs, pre-populating disabled SAE
                    // prevents SAE auto-upgrade while keeping WPA2-PSK 100% functional.
                    if (Build.VERSION.SDK_INT >= 33) {
                        Method addSp = findMethod(WifiConfiguration.class, "addSecurityParams", int.class);
                        Method setEn = findMethod(WifiConfiguration.class, "setSecurityParamsEnabled", int.class, boolean.class);
                        if (addSp != null && setEn != null) {
                            addSp.invoke(cfg, WifiConfiguration.SECURITY_TYPE_SAE);
                            setEn.invoke(cfg, WifiConfiguration.SECURITY_TYPE_SAE, false);
                        }
                    }
                } catch (Throwable ignored) {
                }
            }
            if (!applied) cfg.allowedKeyManagement.set(WifiConfiguration.KeyMgmt.WPA_PSK);
        }
        return cfg;
    }

    /**
     * Event-driven primary {@code wlan0} association via {@code IWifiManager.connect} +
     * {@link IActionListener} without blocking threads and without invoking
     * {@code setAvoidUnvalidated} or {@code setAcceptUnvalidated}.
     */
    static boolean connectWifiPrimaryAsync(String ssid, String psk, boolean pureSae, boolean hidden,
                                           boolean allowAutojoin, ConnectCallback callback) {
        return connectWifiPrimaryAsync(ssid, psk, false, pureSae, hidden, allowAutojoin, callback);
    }

    static boolean connectWifiPrimaryAsync(String ssid, String psk, boolean rawHexPmk, boolean pureSae,
                                           boolean hidden, boolean allowAutojoin, ConnectCallback callback) {
        IBinder wb = wrapService(Context.WIFI_SERVICE);
        if (wb == null || ssid == null || ssid.isEmpty()) return false;
        try {
            IWifiManager svc = IWifiManager.Stub.asInterface(wb);
            if (svc == null) return false;
            int callerUid = effectiveUid();
            IBinder pb = wrapService("package");
            List<String> pkgs = candidateCallingPackages(callerUid, pb);
            List<AttributionSource> attrs = buildAttributionSources(callerUid, pb);
            purgeStaleConfiguredWifiNetworks(svc, ssid, psk, pkgs, attrs);
            WifiConfiguration cfg = buildWifiConfiguration(ssid, psk, rawHexPmk, pureSae, hidden, allowAutojoin);
            return dispatchConnectWithPkgFallback(svc, cfg, pkgs, attrs, 0, callback);
        } catch (Throwable t) {
            Log.w(TAG, "connectWifiPrimaryAsync failed for " + ssid, t);
        }
        return false;
    }

    @SuppressWarnings("deprecation")
    private static void purgeStaleConfiguredWifiNetworks(IWifiManager svc, String ssid, String psk,
                                                         List<String> pkgs, List<AttributionSource> attrs) {
        if (svc == null || ssid == null || ssid.isEmpty()) return;
        String quoted = "\"" + ssid + "\"";
        List<?> existing = null;
        for (String methodName : new String[]{"getPrivilegedConfiguredNetworks", "getConfiguredNetworks"}) {
            if (existing != null && !existing.isEmpty()) break;
            for (Method m : svc.getClass().getMethods()) {
                if (!methodName.equals(m.getName())) continue;
                Class<?>[] pt = m.getParameterTypes();
                for (String pkg : pkgs) {
                    Bundle extras = new Bundle();
                    if (Build.VERSION.SDK_INT >= 31 && !attrs.isEmpty()) {
                        AttributionSource matched = attrs.get(0);
                        for (AttributionSource a : attrs) {
                            if (pkg.equals(a.getPackageName())) {
                                matched = a;
                                break;
                            }
                        }
                        extras.putParcelable(EXTRA_ATTRIBUTION_SOURCE, matched);
                    }
                    Object[] args = new Object[pt.length];
                    boolean supported = true;
                    for (int i = 0; i < pt.length; i++) {
                        if (pt[i] == String.class) args[i] = (i == 0) ? pkg : null;
                        else if (pt[i] == Bundle.class) args[i] = extras;
                        else { supported = false; break; }
                    }
                    if (!supported) continue;
                    try {
                        Object res = m.invoke(svc, args);
                        if (res != null) {
                            Method getList = findMethod(res.getClass(), "getList");
                            if (getList != null) {
                                Object listObj = getList.invoke(res);
                                if (listObj instanceof List) {
                                    existing = (List<?>) listObj;
                                    break;
                                }
                            } else if (res instanceof List) {
                                existing = (List<?>) res;
                                break;
                            }
                        }
                    } catch (Throwable ignored) {
                    }
                }
                if (existing != null && !existing.isEmpty()) break;
            }
        }
        if (existing == null || existing.isEmpty()) return;
        boolean freshCredentials = psk != null && !psk.isEmpty();
        for (Object item : existing) {
            if (!(item instanceof WifiConfiguration)) continue;
            WifiConfiguration c = (WifiConfiguration) item;
            if (c.networkId < 0) continue;
            if (!quoted.equals(c.SSID) && !ssid.equals(c.SSID)) continue;
            boolean shouldRemove = freshCredentials;
            if (!shouldRemove) {
                try {
                    Method getStatus = findMethod(WifiConfiguration.class, "getNetworkSelectionStatus");
                    if (getStatus != null) {
                        Object st = getStatus.invoke(c);
                        if (st != null) {
                            Method getState = findMethod(st.getClass(), "getNetworkSelectionState");
                            if (getState != null) {
                                Object stateVal = getState.invoke(st);
                                if (stateVal instanceof Integer && ((Integer) stateVal) != 0) {
                                    shouldRemove = true;
                                }
                            }
                        }
                    }
                } catch (Throwable ignored) {
                }
            }
            if (!shouldRemove) continue;
            boolean forgotten = false;
            for (Method fm : svc.getClass().getMethods()) {
                if (!"forget".equals(fm.getName())) continue;
                Class<?>[] pt = fm.getParameterTypes();
                if (pt.length == 0 || pt[0] != int.class) continue;
                Object[] args = new Object[pt.length];
                args[0] = c.networkId;
                for (int i = 1; i < pt.length; i++) {
                    if (pt[i] == IActionListener.class) args[i] = null;
                    else if (pt[i] == String.class) args[i] = pkgs.isEmpty() ? "com.android.shell" : pkgs.get(0);
                    else args[i] = null;
                }
                try {
                    fm.invoke(svc, args);
                    forgotten = true;
                    Log.i(TAG, "purged stale Wi-Fi config netId=" + c.networkId + " for " + ssid);
                    break;
                } catch (Throwable ignored) {
                }
            }
            if (!forgotten) {
                for (String pkg : pkgs) {
                    try {
                        Method rm = findMethod(svc.getClass(), "removeNetwork", int.class, String.class);
                        if (rm != null && isSuccessReturn(rm.invoke(svc, c.networkId, pkg))) break;
                    } catch (Throwable ignored) {
                    }
                }
            }
        }
    }

    private static boolean dispatchConnectWithPkgFallback(IWifiManager svc, WifiConfiguration cfg,
                                                          List<String> pkgs, List<AttributionSource> attrs,
                                                          int startIndex, ConnectCallback callback) {
        for (int i = startIndex; i < pkgs.size(); i++) {
            final String pkg = pkgs.get(i);
            final int nextIndex = i + 1;
            IActionListener listener = new IActionListener.Stub() {
                @Override
                public void onSuccess() {
                    if (callback != null) callback.onAccepted();
                }

                @Override
                public void onFailure(int reason) {
                    if (nextIndex < pkgs.size()
                            && dispatchConnectWithPkgFallback(svc, cfg, pkgs, attrs, nextIndex, callback)) {
                        return;
                    }
                    if (callback != null) callback.onFailure(reason);
                }
            };
            Bundle extras = new Bundle();
            if (Build.VERSION.SDK_INT >= 31 && !attrs.isEmpty()) {
                AttributionSource matched = attrs.get(0);
                for (AttributionSource a : attrs) {
                    if (pkg.equals(a.getPackageName())) {
                        matched = a;
                        break;
                    }
                }
                extras.putParcelable(EXTRA_ATTRIBUTION_SOURCE, matched);
            }
            if (dispatchWifiConnect(svc, cfg, listener, pkg, extras)) {
                return true;
            }
        }
        return false;
    }

    private static boolean dispatchWifiConnect(IWifiManager svc, WifiConfiguration cfg,
                                               IActionListener listener, String pkg, Bundle extras) {
        if (Build.VERSION.SDK_INT >= 31) {
            try {
                svc.connect(cfg, -1, listener, pkg, extras);
                return true;
            } catch (Throwable ignored) {
            }
        }
        if (Build.VERSION.SDK_INT >= 30) {
            try {
                svc.connect(cfg, -1, listener);
                return true;
            } catch (Throwable ignored) {
            }
        }
        for (Method m : svc.getClass().getMethods()) {
            if (!"connect".equals(m.getName())) continue;
            Class<?>[] pt = m.getParameterTypes();
            if (pt.length == 0 || pt[0] != WifiConfiguration.class) continue;
            Object[] args = new Object[pt.length];
            Binder token = new Binder();
            for (int i = 0; i < pt.length; i++) {
                if (pt[i] == WifiConfiguration.class) args[i] = cfg;
                else if (pt[i] == int.class) args[i] = (i == 1) ? -1 : 0;
                else if (pt[i] == IActionListener.class) args[i] = listener;
                else if (pt[i] == String.class) args[i] = pkg;
                else if (pt[i] == Bundle.class) args[i] = extras;
                else if (pt[i] == IBinder.class) args[i] = token;
                else args[i] = null;
            }
            try {
                m.invoke(svc, args);
                return true;
            } catch (Throwable ignored) {
            }
        }
        return false;
    }

    // ---- Full Privileged Bluetooth Control Plane ----

    private static Object obtainPrivilegedBluetoothService(BluetoothAdapter adapter) {
        if (!isAvailable()) return null;
        try {
            Object rawSvc = null;
            if (adapter != null) {
                for (String fieldName : new String[]{"mService", "sService"}) {
                    try {
                        Field f = BluetoothAdapter.class.getDeclaredField(fieldName);
                        f.setAccessible(true);
                        rawSvc = f.get(adapter);
                        if (rawSvc != null) break;
                    } catch (Throwable ignored) {
                    }
                }
                if (!(rawSvc instanceof IInterface)) {
                    Method gm = findMethod(BluetoothAdapter.class, "getBluetoothService");
                    if (gm != null) rawSvc = gm.invoke(adapter);
                }
            }
            if (!(rawSvc instanceof IInterface)) {
                IBinder b = wrapService("bluetooth");
                if (b != null) return android.bluetooth.IBluetooth.Stub.asInterface(b);
                return null;
            }
            IBinder rawBinder = ((IInterface) rawSvc).asBinder();
            IBinder wrapped = wrapBinder(rawBinder);
            if (wrapped == null) return null;
            for (Class<?> iface : rawSvc.getClass().getInterfaces()) {
                if (IInterface.class.isAssignableFrom(iface) && iface != IInterface.class) {
                    for (Class<?> inner : iface.getDeclaredClasses()) {
                        if ("Stub".equals(inner.getSimpleName())) {
                            Method asIface = findMethod(inner, "asInterface", IBinder.class);
                            if (asIface != null) return asIface.invoke(null, wrapped);
                        }
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    static boolean setBluetoothEnabled(boolean enable) {
        IBinder btBinder = wrapService("bluetooth_manager");
        if (btBinder == null) return false;
        try {
            IBluetoothManager mgr = IBluetoothManager.Stub.asInterface(btBinder);
            if (mgr == null) return false;
            int uid = effectiveUid();
            IBinder pb = wrapService("package");
            if (Build.VERSION.SDK_INT >= 31) {
                for (AttributionSource attr : buildAttributionSources(uid, pb)) {
                    try {
                        boolean ok = enable ? mgr.enable(attr) : mgr.disable(attr, true);
                        if (ok) return true;
                    } catch (Throwable ignored) {
                    }
                }
            }
            for (String pkg : candidateCallingPackages(uid, pb)) {
                try {
                    boolean ok = enable ? mgr.enable(pkg) : mgr.disable(pkg, true);
                    if (ok) return true;
                } catch (Throwable ignored) {
                }
            }
            return enable ? mgr.enable() : mgr.disable();
        } catch (Throwable ignored) {
            return false;
        }
    }

    @SuppressLint("MissingPermission")
    @SuppressWarnings("deprecation")
    static boolean setBluetoothEnabled(Context ctx, BluetoothAdapter adapter, boolean enable) {
        if (setBluetoothEnabled(enable)) return true;
        BluetoothAdapter bt = adapter != null ? adapter : BluetoothAdapter.getDefaultAdapter();
        if (bt != null) {
            try {
                if (enable ? bt.enable() : bt.disable()) return true;
            } catch (Throwable ignored) {
            }
        }
        Context c = ctx != null ? ctx : appContext;
        if (enable && c != null) {
            try {
                Intent req = new Intent(BluetoothAdapter.ACTION_REQUEST_ENABLE);
                req.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                c.startActivity(req);
                return true;
            } catch (Throwable ignored) {
            }
        }
        return false;
    }

    /** Sets Bluetooth discoverability (e.g. SCAN_MODE_CONNECTABLE_DISCOVERABLE) with zero system popup. */
    static boolean setBluetoothScanMode(BluetoothAdapter adapter, int scanMode, int durationSeconds) {
        BluetoothAdapter bt = adapter != null ? adapter : BluetoothAdapter.getDefaultAdapter();
        Object svc = obtainPrivilegedBluetoothService(bt);
        if (svc != null) {
            int uid = effectiveUid();
            IBinder pb = wrapService("package");
            List<AttributionSource> attrs = buildAttributionSources(uid, pb);
            try {
                if (Build.VERSION.SDK_INT >= 31) {
                    for (AttributionSource attr : attrs) {
                        Method m3 = findMethod(svc.getClass(), "setScanMode", int.class, int.class, AttributionSource.class);
                        if (m3 != null) {
                            Object r = m3.invoke(svc, scanMode, durationSeconds, attr);
                            if (isSuccessReturn(r)) return true;
                        }
                        Method m2 = findMethod(svc.getClass(), "setScanMode", int.class, AttributionSource.class);
                        if (m2 != null) {
                            Object r = m2.invoke(svc, scanMode, attr);
                            if (isSuccessReturn(r)) return true;
                        }
                    }
                }
                Method mLegacy2 = findMethod(svc.getClass(), "setScanMode", int.class, int.class);
                if (mLegacy2 != null && isSuccessReturn(mLegacy2.invoke(svc, scanMode, durationSeconds))) return true;
                Method mLegacy1 = findMethod(svc.getClass(), "setScanMode", int.class);
                if (mLegacy1 != null && isSuccessReturn(mLegacy1.invoke(svc, scanMode))) return true;
            } catch (Throwable ignored) {
            }
        }
        if (bt != null) {
            try {
                Method m2 = findMethod(BluetoothAdapter.class, "setScanMode", int.class, int.class);
                if (m2 != null && isSuccessReturn(m2.invoke(bt, scanMode, durationSeconds))) return true;
                Method m1 = findMethod(BluetoothAdapter.class, "setScanMode", int.class);
                if (m1 != null && isSuccessReturn(m1.invoke(bt, scanMode))) return true;
            } catch (Throwable ignored) {
            }
        }
        return false;
    }

    @SuppressLint("MissingPermission")
    static boolean startBluetoothDiscovery(BluetoothAdapter adapter) {
        BluetoothAdapter bt = adapter != null ? adapter : BluetoothAdapter.getDefaultAdapter();
        if (invokeBtAdapterOp(bt, "startDiscovery")) return true;
        if (bt != null) {
            try {
                return bt.startDiscovery();
            } catch (Throwable ignored) {
            }
        }
        return false;
    }

    @SuppressLint("MissingPermission")
    static boolean cancelBluetoothDiscovery(BluetoothAdapter adapter) {
        BluetoothAdapter bt = adapter != null ? adapter : BluetoothAdapter.getDefaultAdapter();
        if (invokeBtAdapterOp(bt, "cancelDiscovery")) return true;
        if (bt != null) {
            try {
                return bt.cancelDiscovery();
            } catch (Throwable ignored) {
            }
        }
        return false;
    }

    private static boolean invokeBtAdapterOp(BluetoothAdapter adapter, String methodName) {
        Object svc = obtainPrivilegedBluetoothService(adapter);
        if (svc == null) return false;
        int uid = effectiveUid();
        IBinder pb = wrapService("package");
        try {
            if (Build.VERSION.SDK_INT >= 31) {
                for (AttributionSource attr : buildAttributionSources(uid, pb)) {
                    Method m2 = findMethod(svc.getClass(), methodName, AttributionSource.class);
                    if (m2 != null && isSuccessReturn(m2.invoke(svc, attr))) return true;
                    for (String pkg : candidateCallingPackages(uid, pb)) {
                        Method mPkg = findMethod(svc.getClass(), methodName, String.class, String.class);
                        if (mPkg != null && isSuccessReturn(mPkg.invoke(svc, pkg, null))) return true;
                    }
                }
            }
            for (String pkg : candidateCallingPackages(uid, pb)) {
                Method m1 = findMethod(svc.getClass(), methodName, String.class);
                if (m1 != null && isSuccessReturn(m1.invoke(svc, pkg))) return true;
            }
            Method m0 = findMethod(svc.getClass(), methodName);
            if (m0 != null && isSuccessReturn(m0.invoke(svc))) return true;
        } catch (Throwable ignored) {
        }
        return false;
    }

    @SuppressLint("MissingPermission")
    static boolean fetchBluetoothUuidsWithSdp(BluetoothDevice dev) {
        return fetchBluetoothUuidsWithSdp(BluetoothAdapter.getDefaultAdapter(), dev);
    }

    @SuppressLint("MissingPermission")
    static boolean fetchBluetoothUuidsWithSdp(BluetoothAdapter adapter, BluetoothDevice dev) {
        if (dev == null) return false;
        Object svc = obtainPrivilegedBluetoothService(adapter != null ? adapter : BluetoothAdapter.getDefaultAdapter());
        if (svc != null) {
            int uid = effectiveUid();
            IBinder pb = wrapService("package");
            try {
                if (Build.VERSION.SDK_INT >= 31) {
                    for (AttributionSource attr : buildAttributionSources(uid, pb)) {
                        Method m3 = findMethod(svc.getClass(), "fetchRemoteUuidsWithAttribution",
                                BluetoothDevice.class, int.class, AttributionSource.class);
                        if (m3 != null && isSuccessReturn(m3.invoke(svc, dev, 0, attr))) return true;
                        Method m2 = findMethod(svc.getClass(), "fetchRemoteUuids",
                                BluetoothDevice.class, AttributionSource.class);
                        if (m2 != null && isSuccessReturn(m2.invoke(svc, dev, attr))) return true;
                    }
                }
                Method m1 = findMethod(svc.getClass(), "fetchRemoteUuids", BluetoothDevice.class);
                if (m1 != null && isSuccessReturn(m1.invoke(svc, dev))) return true;
            } catch (Throwable ignored) {
            }
        }
        try {
            return dev.fetchUuidsWithSdp();
        } catch (Throwable ignored) {
            return false;
        }
    }

    @SuppressLint("MissingPermission")
    static boolean createBluetoothBond(BluetoothDevice dev) {
        return createBluetoothBond(BluetoothAdapter.getDefaultAdapter(), dev, BluetoothDevice.TRANSPORT_AUTO);
    }

    @SuppressLint("MissingPermission")
    static boolean createBluetoothBond(BluetoothAdapter adapter, BluetoothDevice dev, int transport) {
        if (dev == null) return false;
        Object svc = obtainPrivilegedBluetoothService(adapter != null ? adapter : BluetoothAdapter.getDefaultAdapter());
        if (svc != null) {
            int uid = effectiveUid();
            IBinder pb = wrapService("package");
            try {
                if (Build.VERSION.SDK_INT >= 31) {
                    for (AttributionSource attr : buildAttributionSources(uid, pb)) {
                        for (Method m : svc.getClass().getMethods()) {
                            if (!"createBond".equals(m.getName())) continue;
                            Class<?>[] pt = m.getParameterTypes();
                            if (pt.length == 4 && pt[0] == BluetoothDevice.class && pt[1] == int.class
                                    && pt[3] == AttributionSource.class) {
                                if (isSuccessReturn(m.invoke(svc, dev, transport, null, attr))) return true;
                            } else if (pt.length == 3 && pt[0] == BluetoothDevice.class && pt[1] == int.class
                                    && pt[2] == AttributionSource.class) {
                                if (isSuccessReturn(m.invoke(svc, dev, transport, attr))) return true;
                            }
                        }
                    }
                }
                Method m2 = findMethod(svc.getClass(), "createBond", BluetoothDevice.class, int.class);
                if (m2 != null && isSuccessReturn(m2.invoke(svc, dev, transport))) return true;
            } catch (Throwable ignored) {
            }
        }
        try {
            return dev.createBond();
        } catch (Throwable ignored) {
            return false;
        }
    }

    static boolean removeBluetoothBond(BluetoothDevice dev) {
        return removeBluetoothBond(BluetoothAdapter.getDefaultAdapter(), dev);
    }

    static boolean removeBluetoothBond(BluetoothAdapter adapter, BluetoothDevice dev) {
        if (dev == null) return false;
        if (invokeBtDeviceOp(adapter != null ? adapter : BluetoothAdapter.getDefaultAdapter(), dev, "removeBond")) {
            return true;
        }
        try {
            Method m = findMethod(BluetoothDevice.class, "removeBond");
            if (m != null && isSuccessReturn(m.invoke(dev))) return true;
        } catch (Throwable ignored) {
        }
        return false;
    }

    @SuppressLint("MissingPermission")
    static boolean setBluetoothPairingConfirmation(BluetoothDevice dev, boolean confirm) {
        return setBluetoothPairingConfirmation(BluetoothAdapter.getDefaultAdapter(), dev, confirm);
    }

    @SuppressLint("MissingPermission")
    static boolean setBluetoothPairingConfirmation(BluetoothAdapter adapter, BluetoothDevice dev, boolean confirm) {
        if (dev == null) return false;
        Object svc = obtainPrivilegedBluetoothService(adapter != null ? adapter : BluetoothAdapter.getDefaultAdapter());
        if (svc != null) {
            int uid = effectiveUid();
            IBinder pb = wrapService("package");
            try {
                if (Build.VERSION.SDK_INT >= 31) {
                    for (AttributionSource attr : buildAttributionSources(uid, pb)) {
                        Method m = findMethod(svc.getClass(), "setPairingConfirmation",
                                BluetoothDevice.class, boolean.class, AttributionSource.class);
                        if (m != null && isSuccessReturn(m.invoke(svc, dev, confirm, attr))) return true;
                    }
                }
                Method m = findMethod(svc.getClass(), "setPairingConfirmation", BluetoothDevice.class, boolean.class);
                if (m != null && isSuccessReturn(m.invoke(svc, dev, confirm))) return true;
            } catch (Throwable ignored) {
            }
        }
        try {
            return dev.setPairingConfirmation(confirm);
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static boolean invokeBtDeviceOp(BluetoothAdapter adapter, BluetoothDevice dev, String methodName) {
        Object svc = obtainPrivilegedBluetoothService(adapter);
        if (svc == null || dev == null) return false;
        int uid = effectiveUid();
        IBinder pb = wrapService("package");
        try {
            if (Build.VERSION.SDK_INT >= 31) {
                for (AttributionSource attr : buildAttributionSources(uid, pb)) {
                    Method m = findMethod(svc.getClass(), methodName, BluetoothDevice.class, AttributionSource.class);
                    if (m != null && isSuccessReturn(m.invoke(svc, dev, attr))) return true;
                }
            }
            Method m = findMethod(svc.getClass(), methodName, BluetoothDevice.class);
            if (m != null && isSuccessReturn(m.invoke(svc, dev))) return true;
        } catch (Throwable ignored) {
        }
        return false;
    }

    static boolean setBluetoothProfileConnection(BluetoothProfile proxy, BluetoothDevice dev, boolean connect) {
        if (proxy == null || dev == null) return false;
        if (!isAvailable()) return invokeSdkProfileConnection(proxy, dev, connect);
        try {
            Object rawSvc = null;
            for (String fieldName : new String[]{"mService", "sService"}) {
                try {
                    Field f = proxy.getClass().getDeclaredField(fieldName);
                    f.setAccessible(true);
                    rawSvc = f.get(proxy);
                    if (rawSvc != null) break;
                } catch (Throwable ignored) {
                }
            }
            if (!(rawSvc instanceof IInterface)) {
                Method gm = findMethod(proxy.getClass(), "getService");
                if (gm != null) rawSvc = gm.invoke(proxy);
            }
            if (!(rawSvc instanceof IInterface)) return false;
            IBinder wrapped = wrapBinder(((IInterface) rawSvc).asBinder());
            if (wrapped == null) return false;

            Class<?> stubCls = null;
            for (Class<?> iface : rawSvc.getClass().getInterfaces()) {
                if (IInterface.class.isAssignableFrom(iface) && iface != IInterface.class) {
                    for (Class<?> inner : iface.getDeclaredClasses()) {
                        if ("Stub".equals(inner.getSimpleName())) {
                            stubCls = inner;
                            break;
                        }
                    }
                }
                if (stubCls != null) break;
            }
            if (stubCls == null) return false;
            Method asIface = findMethod(stubCls, "asInterface", IBinder.class);
            Object privSvc = asIface != null ? asIface.invoke(null, wrapped) : null;
            if (privSvc == null) return false;

            String baseOp = connect ? "connect" : "disconnect";
            int callerUid = effectiveUid();
            IBinder pb = wrapService("package");
            if (Build.VERSION.SDK_INT >= 31) {
                for (AttributionSource attr : buildAttributionSources(callerUid, pb)) {
                    for (String mName : new String[]{baseOp + "WithAttribution", baseOp}) {
                        Method mAttr = findMethod(privSvc.getClass(), mName, BluetoothDevice.class, AttributionSource.class);
                        if (mAttr != null && isSuccessReturn(mAttr.invoke(privSvc, dev, attr))) return true;
                    }
                }
            }
            Method mPlain = findMethod(privSvc.getClass(), baseOp, BluetoothDevice.class);
            if (mPlain != null && isSuccessReturn(mPlain.invoke(privSvc, dev))) return true;
        } catch (Throwable t) {
            Log.w(TAG, "privileged bluetooth profile " + (connect ? "connect" : "disconnect") + " failed", t);
        }
        return invokeSdkProfileConnection(proxy, dev, connect);
    }

    static boolean invokeSdkProfileConnection(BluetoothProfile proxy, BluetoothDevice dev, boolean connect) {
        if (proxy == null || dev == null) return false;
        try {
            Method m = findMethod(proxy.getClass(), connect ? "connect" : "disconnect", BluetoothDevice.class);
            if (m != null && isSuccessReturn(m.invoke(proxy, dev))) return true;
        } catch (Throwable ignored) {
        }
        return false;
    }

    private static boolean isSuccessReturn(Object r) {
        if (r == null) return true;
        if (r instanceof Boolean) return (Boolean) r;
        if (r instanceof Integer) return ((Integer) r) == 0 || ((Integer) r) == 1;
        return true;
    }

    // ---- USB Gadget Passthrough (UID-0 ConfigFS + FunctionFS via PrivilegeRootServer) ----

    interface UsbGadgetEnableCallback {
        void onResult(ParcelFileDescriptor[] endpoints, String error);
    }

    private static final Binder USB_CLIENT_WATCHER = new Binder();

    static void enableUsbMuxGadgetAsync(Context ctx, String udid, boolean keepAdb, UsbGadgetEnableCallback callback) {
        if (ctx != null) init(ctx);
        obtainRootServerBinder(new RootBinderCallback() {
            @Override
            public void onReady(IBinder rootServer) {
                Parcel data = Parcel.obtain();
                Parcel reply = Parcel.obtain();
                try {
                    data.writeInterfaceToken(PrivilegeRootServer.DESCRIPTOR);
                    data.writeString(udid != null ? udid : UsbGadgetController.DEFAULT_GUEST_UDID);
                    data.writeInt(keepAdb ? 1 : 0);
                    data.writeStrongBinder(USB_CLIENT_WATCHER);
                    if (!rootServer.transact(PrivilegeRootServer.CODE_USB_ENABLE, data, reply, 0)) {
                        if (callback != null) callback.onResult(null, "transact_failed");
                        return;
                    }
                    reply.readException();
                    int ok = reply.readInt();
                    if (ok == 1) {
                        ParcelFileDescriptor ep1 = ParcelFileDescriptor.CREATOR.createFromParcel(reply);
                        ParcelFileDescriptor ep2 = ParcelFileDescriptor.CREATOR.createFromParcel(reply);
                        if (callback != null) callback.onResult(new ParcelFileDescriptor[]{ep1, ep2}, null);
                    } else {
                        String err = reply.readString();
                        if (callback != null) callback.onResult(null, err != null ? err : "gadget_error");
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "enableUsbMuxGadgetAsync failed", t);
                    if (callback != null) callback.onResult(null, t.getMessage());
                } finally {
                    reply.recycle();
                    data.recycle();
                }
            }

            @Override
            public void onError(String reason) {
                if (callback != null) callback.onResult(null, reason != null ? reason : "root_unavailable");
            }
        });
    }

    static void disableUsbMuxGadgetAsync(Context ctx, Runnable onDone) {
        if (ctx != null) init(ctx);
        IBinder rootServer = isDirectRootAlive() ? directRootBinder : shizukuRootUserBinder;
        if (rootServer == null || !rootServer.isBinderAlive()) {
            if (onDone != null) onDone.run();
            return;
        }
        new Thread(() -> {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(PrivilegeRootServer.DESCRIPTOR);
                rootServer.transact(PrivilegeRootServer.CODE_USB_DISABLE, data, reply, 0);
                reply.readException();
            } catch (Throwable t) {
                Log.w(TAG, "disableUsbMuxGadgetAsync failed", t);
            } finally {
                reply.recycle();
                data.recycle();
                if (onDone != null) onDone.run();
            }
        }, "idroid-usb-disable").start();
    }
}
