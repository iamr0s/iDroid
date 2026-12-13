// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.annotation.SuppressLint;
import android.app.ContentProviderHolder;
import android.app.IActivityManager;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.IBluetoothManager;
import android.content.AttributionSource;
import android.content.ContentProviderNative;
import android.content.Context;
import android.content.IContentProvider;
import android.content.Intent;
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
import android.os.Process;
import android.os.RemoteException;
import android.util.Log;

import org.lsposed.hiddenapibypass.HiddenApiBypass;

import java.io.FileDescriptor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArraySet;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

import rikka.shizuku.Shizuku;
import rikka.shizuku.ShizukuBinderWrapper;
import rikka.shizuku.SystemServiceHelper;

/**
 * Optional Tier-1 in-process Shizuku IBinder integration (<0.5ms IPC, zero shell subprocesses):
 *  1. Reads the phone's real hardware Bluetooth MAC (via IBluetoothManager + Settings IContentProvider)
 *     so AirPlay SETUP["deviceID"], Bonjour _carplay-ctrl._tcp, IOKit IOMACAddress, and iAP2 match
 *     the Bluetooth MAC expected by WinPlay and OEM Wireless CarPlay head-units.
 *  2. Drives unthrottled Wi-Fi scans and zero-popup primary wlan0 CarPlay SoftAP association via
 *     IWifiManager.connect + allowAutojoin(netId, false) without calling setAvoidUnvalidated or
 *     setAcceptUnvalidated. Falls back gracefully to standard rootless APIs when Shizuku is absent.
 */
@SuppressLint({"PrivateApi", "NewApi", "SoonBlockedPrivateApi", "BlockedPrivateApi", "DiscouragedPrivateApi"})
final class HostShizuku {
    private static final String TAG = "iDroid";
    private static final String PREFS_NAME = "idroid_carplay";
    private static final String KEY_BT_MAC_CACHED = "bt_mac_cached";
    private static final String KEY_BT_MAC_OVERRIDE = "bt_mac_override";
    private static final String EXTRA_ATTRIBUTION_SOURCE = "EXTRA_PARAM_KEY_ATTRIBUTION_SOURCE";
    static final int REQUEST_CODE_SHIZUKU = 0x5348;

    interface Listener {
        void onShizukuStateChanged(boolean granted, String resolvedBtMac);
    }

    private static final AtomicBoolean hiddenApiUnlocked = new AtomicBoolean(false);
    private static final AtomicBoolean initialized = new AtomicBoolean(false);
    private static final AtomicBoolean autoPromptedThisProcess = new AtomicBoolean(false);
    private static final AtomicBoolean syncingPrivilege = new AtomicBoolean(false);
    private static final AtomicBoolean liveMacVerified = new AtomicBoolean(false);
    private static final ConcurrentHashMap<String, Method> methodCache = new ConcurrentHashMap<>();
    private static final ConcurrentHashMap<Integer, List<String>> cachedPackagesByUid = new ConcurrentHashMap<>();
    private static final CopyOnWriteArraySet<Listener> listeners = new CopyOnWriteArraySet<>();
    private static final Binder ATTR_TOKEN = new Binder();
    private static volatile Context appContext;
    private static volatile String cachedBtMac = "";

    private static final Shizuku.OnBinderReceivedListener BINDER_RECEIVED = () -> {
        Log.i(TAG, "shizuku: binder received (granted=" + isGranted() + ")");
        if (isGranted()) {
            onPrivilegeReady();
        } else {
            notifyListeners();
        }
    };

    private static final Shizuku.OnBinderDeadListener BINDER_DEAD = () -> {
        Log.w(TAG, "shizuku: binder dead");
        cachedPackagesByUid.clear();
        notifyListeners();
    };

    private static final Shizuku.OnRequestPermissionResultListener PERM_RESULT = (requestCode, grantResult) -> {
        Log.i(TAG, "shizuku: permission result=" + grantResult);
        if (grantResult == PackageManager.PERMISSION_GRANTED) {
            onPrivilegeReady();
        } else {
            notifyListeners();
        }
    };

    private HostShizuku() { }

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
        loadCachedBtMac(appContext);
        if (initialized.compareAndSet(false, true)) {
            try {
                Shizuku.addBinderReceivedListenerSticky(BINDER_RECEIVED);
                Shizuku.addBinderDeadListener(BINDER_DEAD);
                Shizuku.addRequestPermissionResultListener(PERM_RESULT);
            } catch (Throwable t) {
                Log.w(TAG, "shizuku listener registration failed", t);
            }
        }
        if (isGranted()) {
            onPrivilegeReady();
        }
    }

    static void addListener(Listener l) {
        if (l != null) listeners.add(l);
    }

    static void removeListener(Listener l) {
        if (l != null) listeners.remove(l);
    }

    static boolean isRunning() {
        try {
            return Shizuku.pingBinder() && Shizuku.getVersion() >= 11;
        } catch (Throwable ignored) {
            return false;
        }
    }

    static boolean isGranted() {
        if (!isRunning()) return false;
        try {
            return Shizuku.checkSelfPermission() == PackageManager.PERMISSION_GRANTED;
        } catch (Throwable ignored) {
            return false;
        }
    }

    static boolean isAvailable() {
        return isGranted();
    }

    static int shizukuUid() {
        try {
            return Shizuku.getUid();
        } catch (Throwable ignored) {
            return 2000;
        }
    }

    static int currentUserId() {
        return Process.myUid() / 100000;
    }

    static void requestPermissionOnceIfRunning() {
        if (isRunning() && !isGranted() && autoPromptedThisProcess.compareAndSet(false, true)) {
            try {
                Shizuku.requestPermission(REQUEST_CODE_SHIZUKU);
            } catch (Throwable ignored) {
            }
        }
    }

    static boolean requestPermissionOrOpenManager(Context context) {
        if (isRunning() && !isGranted()) {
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

    static String statusSummary() {
        String mac = isValidHardwareMac(cachedBtMac) ? cachedBtMac : "未解析";
        if (isGranted()) {
            int uid = shizukuUid();
            String mode = (uid == 0) ? "Root" : ("ADB uid=" + uid);
            return "已授权 (" + mode + ") · 蓝牙 MAC " + mac;
        }
        if (isRunning()) {
            return "运行中（点击授权静默 Wi-Fi 与真实蓝牙 MAC） · " + mac;
        }
        return "未运行（免 Root 模式） · 蓝牙 MAC " + mac;
    }

    private static void onPrivilegeReady() {
        if (!syncingPrivilege.compareAndSet(false, true)) return;
        new Thread(() -> {
            try {
                ensurePowerSaveWhitelist();
                String mac = resolveBluetoothMac(appContext);
                Log.i(TAG, "shizuku ready: uid=" + shizukuUid() + " btMac=" + mac);
                notifyListeners();
            } finally {
                syncingPrivilege.set(false);
            }
        }, "shizuku-sync").start();
    }

    private static void notifyListeners() {
        boolean granted = isGranted();
        String mac = cachedBtMac;
        for (Listener l : listeners) {
            try {
                l.onShizukuStateChanged(granted, mac);
            } catch (Throwable ignored) {
            }
        }
    }

    /**
     * Extends android.os.Binder so Android 13-17 AIDL Stub.Proxy calls to Parcel.obtain(asBinder())
     * pass a genuine Binder with a valid native JavaBBinderHolder into Parcel.markForBinder(),
     * eliminating JavaBinder "ibinderForJavaObject: ... is not a Binder object" and Parcel
     * "Native binder in markForBinder is null" warnings while forwarding transactions via Shizuku.
     */
    private static final class NativeSafeShizukuBinder extends Binder {
        private final IBinder raw;
        private final ShizukuBinderWrapper delegate;

        NativeSafeShizukuBinder(IBinder raw) {
            super();
            this.raw = raw;
            this.delegate = new ShizukuBinderWrapper(raw);
        }

        @Override
        protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
            return delegate.transact(code, data, reply, flags);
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
            return delegate.pingBinder();
        }

        @Override
        public boolean isBinderAlive() {
            return delegate.isBinderAlive();
        }

        @Override
        public IInterface queryLocalInterface(String descriptor) {
            return null;
        }

        @Override
        public void dump(FileDescriptor fd, String[] args) {
            try {
                delegate.dump(fd, args);
            } catch (RemoteException ignored) {
            }
        }

        @Override
        public void dumpAsync(FileDescriptor fd, String[] args) {
            try {
                delegate.dumpAsync(fd, args);
            } catch (RemoteException ignored) {
            }
        }

        @Override
        public void linkToDeath(DeathRecipient recipient, int flags) {
            try {
                delegate.linkToDeath(recipient, flags);
            } catch (RemoteException ignored) {
            }
        }

        @Override
        public boolean unlinkToDeath(DeathRecipient recipient, int flags) {
            return delegate.unlinkToDeath(recipient, flags);
        }
    }

    static IBinder wrapBinder(IBinder raw) {
        if (raw == null) return null;
        return (raw instanceof NativeSafeShizukuBinder) ? raw : new NativeSafeShizukuBinder(raw);
    }

    static IBinder wrapService(String name) {
        if (!isAvailable()) return null;
        unlockHiddenApis();
        try {
            IBinder raw = SystemServiceHelper.getSystemService(name);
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

    private static void loadCachedBtMac(Context ctx) {
        if (ctx == null) return;
        try {
            SharedPreferences sp = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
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

    static String getCachedBluetoothMac() {
        return cachedBtMac;
    }

    static String resolveBluetoothMac(Context ctx) {
        Context c = ctx != null ? ctx.getApplicationContext() : appContext;
        if (c != null && appContext == null) appContext = c;
        loadCachedBtMac(c);
        if (c != null) {
            try {
                SharedPreferences sp = c.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
                String ov = sp.getString(KEY_BT_MAC_OVERRIDE, "");
                if (isValidHardwareMac(ov)) {
                    cachedBtMac = ov.trim().toUpperCase(Locale.US);
                    return cachedBtMac;
                }
            } catch (Throwable ignored) {
            }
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
        return cachedBtMac;
    }

    private static List<String> candidateCallingPackages(int callerUid, IBinder pkgMgrBinder) {
        List<String> cached = cachedPackagesByUid.get(callerUid);
        if (cached != null && !cached.isEmpty()) return cached;
        LinkedHashSet<String> set = new LinkedHashSet<>();
        boolean resolvedFromPm = false;
        if (pkgMgrBinder != null) {
            try {
                IPackageManager pm = IPackageManager.Stub.asInterface(pkgMgrBinder);
                if (pm != null) {
                    String[] pkgs = pm.getPackagesForUid(callerUid);
                    if (pkgs != null && pkgs.length > 0) {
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
        set.add("com.android.shell");
        if (callerUid == 0) {
            set.add("root");
            set.add("android");
        }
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

    private static void setTokenOnAttributionState(Object state) {
        if (state == null) return;
        for (Field tf : getInstanceFieldsSafe(state.getClass())) {
            if ("token".equals(tf.getName()) && IBinder.class.isAssignableFrom(tf.getType())) {
                try {
                    tf.setAccessible(true);
                    tf.set(state, ATTR_TOKEN);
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
                Object out = HiddenApiBypass.invoke(AttributionSource.class, src, "withToken", ATTR_TOKEN);
                if (out instanceof AttributionSource) {
                    return (AttributionSource) out;
                }
            } catch (Throwable ignored) {
            }
        }
        for (Class<?> paramType : new Class<?>[]{IBinder.class, Binder.class}) {
            Method wt = findMethod(AttributionSource.class, "withToken", paramType);
            if (wt != null) {
                try {
                    Object out = wt.invoke(src, ATTR_TOKEN);
                    if (out instanceof AttributionSource) {
                        return (AttributionSource) out;
                    }
                } catch (Throwable ignored) {
                }
            }
        }
        for (Field f : getInstanceFieldsSafe(AttributionSource.class)) {
            if ("mAttributionSourceState".equals(f.getName()) || f.getType().getName().endsWith("AttributionSourceState")) {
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
    private static List<AttributionSource> buildAttributionSources(int callerUid, IBinder pkgMgrBinder) {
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

    private static Method findMethod(Class<?> cls, String name, Class<?>... params) {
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
                    if (m3 != null) {
                        holder = (ContentProviderHolder) m3.invoke(am, "settings", userId, token);
                    }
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
                } catch (Throwable t2) {
                    Method m = findMethod(btSvc.getClass(), "getAddress");
                    if (m != null) {
                        Object r = m.invoke(btSvc);
                        if (r instanceof String && isValidHardwareMac((String) r)) {
                            return ((String) r).trim().toUpperCase(Locale.US);
                        }
                    }
                }
            }
        } catch (Throwable ignored) {
        }
        return null;
    }

    private static String readBluetoothMacFromBinder() {
        int callerUid = shizukuUid();
        int userId = currentUserId();
        IBinder pkgBinder = wrapService("package");
        // Under ADB Shizuku (uid=2000), LOCAL_MAC_ADDRESS is restricted on Android 13+, whereas
        // settings GET_secure bluetooth_address succeeds immediately without SecurityException.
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
            Class<?> stubCls = Class.forName("android.os.IDeviceIdleController$Stub");
            Object svc = stubCls.getMethod("asInterface", IBinder.class).invoke(null, raw);
            if (svc != null) {
                Method m = findMethod(svc.getClass(), "addPowerSaveWhitelistApp", String.class);
                if (m != null) m.invoke(svc, appContext.getPackageName());
            }
        } catch (Throwable ignored) {
        }
    }

    // ---- In-Process IWifiManager Privileged Operations ----

    static boolean setWifiEnabled(boolean enable) {
        IBinder wb = wrapService(Context.WIFI_SERVICE);
        if (wb == null) return false;
        try {
            IWifiManager svc = IWifiManager.Stub.asInterface(wb);
            if (svc == null) return false;
            IBinder pb = wrapService("package");
            for (String pkg : candidateCallingPackages(shizukuUid(), pb)) {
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
            for (String pkg : candidateCallingPackages(shizukuUid(), pb)) {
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

    static WifiInfo getPrivilegedConnectionInfo() {
        IBinder wb = wrapService(Context.WIFI_SERVICE);
        if (wb == null) return null;
        try {
            IWifiManager svc = IWifiManager.Stub.asInterface(wb);
            if (svc == null) return null;
            IBinder pb = wrapService("package");
            for (String pkg : candidateCallingPackages(shizukuUid(), pb)) {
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

    @SuppressWarnings("deprecation")
    private static WifiConfiguration buildWifiConfiguration(String ssid, String psk, boolean pureSae, boolean hidden) {
        WifiConfiguration cfg = new WifiConfiguration();
        cfg.SSID = "\"" + ssid + "\"";
        cfg.hiddenSSID = hidden;
        try {
            cfg.getClass().getField("allowAutojoin").setBoolean(cfg, false);
        } catch (Throwable ignored) {
        }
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
        } else if (pureSae) {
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
            cfg.preSharedKey = "\"" + psk + "\"";
            boolean applied = false;
            if (Build.VERSION.SDK_INT >= 30) {
                try {
                    cfg.setSecurityParams(WifiConfiguration.SECURITY_TYPE_PSK);
                    applied = true;
                } catch (Throwable ignored) {
                }
            }
            if (!applied) cfg.allowedKeyManagement.set(WifiConfiguration.KeyMgmt.WPA_PSK);
        }
        return cfg;
    }

    /**
     * Switches primary wlan0 directly to the target CarPlay SoftAP via IWifiManager.connect
     * with zero Android chooser dialogs and zero setAvoidUnvalidated/setAcceptUnvalidated calls.
     */
    static boolean connectWifiPrimary(String ssid, String psk, boolean pureSae, boolean hidden, long timeoutMs) {
        IBinder wb = wrapService(Context.WIFI_SERVICE);
        if (wb == null || ssid == null || ssid.isEmpty()) return false;
        try {
            IWifiManager svc = IWifiManager.Stub.asInterface(wb);
            if (svc == null) return false;
            int callerUid = shizukuUid();
            IBinder pb = wrapService("package");
            List<String> pkgs = candidateCallingPackages(callerUid, pb);
            List<AttributionSource> attrs = buildAttributionSources(callerUid, pb);
            WifiConfiguration cfg = buildWifiConfiguration(ssid, psk, pureSae, hidden);

            if (Build.VERSION.SDK_INT >= 30) {
                Boolean api30Res = Api30ConnectBridge.connect(svc, cfg, pkgs, attrs, timeoutMs);
                if (api30Res != null) return api30Res;
            }

            for (String pkg : pkgs) {
                Bundle extras = new Bundle();
                if (Build.VERSION.SDK_INT >= 31 && !attrs.isEmpty()) {
                    extras.putParcelable(EXTRA_ATTRIBUTION_SOURCE, attrs.get(0));
                }
                int netId = -1;
                try {
                    netId = (Build.VERSION.SDK_INT >= 31)
                            ? svc.addOrUpdateNetwork(cfg, pkg, extras)
                            : svc.addOrUpdateNetwork(cfg, pkg);
                } catch (Throwable t) {
                    try { netId = svc.addOrUpdateNetwork(cfg, pkg); } catch (Throwable ignored) { }
                }
                if (netId >= 0) {
                    boolean ok = false;
                    try { ok = svc.enableNetwork(netId, true, pkg); } catch (Throwable ignored) { }
                    disableWifiAutojoin(netId);
                    if (ok) return true;
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "shizuku connectWifiPrimary failed for " + ssid, t);
        }
        return false;
    }

    /**
     * Invokes BluetoothA2dp / BluetoothHeadset connect or disconnect through a Shizuku-wrapped
     * profile binder (<0.5ms in-process IPC with BLUETOOTH_PRIVILEGED UID), falling back cleanly
     * when Shizuku is unavailable.
     */
    static boolean setBluetoothProfileConnection(BluetoothProfile proxy, BluetoothDevice dev, boolean connect) {
        if (proxy == null || dev == null || !isGranted()) return false;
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
            IBinder rawBinder = ((IInterface) rawSvc).asBinder();
            if (rawBinder == null) return false;
            IBinder wrapped = wrapBinder(rawBinder);

            Class<?> stubCls = null;
            for (Class<?> iface : rawSvc.getClass().getInterfaces()) {
                if (IInterface.class.isAssignableFrom(iface) && iface != IInterface.class) {
                    for (Class<?> inner : iface.getDeclaredClasses()) {
                        if (inner.getSimpleName().equals("Stub")) {
                            stubCls = inner;
                            break;
                        }
                    }
                }
                if (stubCls != null) break;
            }
            if (stubCls == null) return false;
            Method asIface = findMethod(stubCls, "asInterface", IBinder.class);
            if (asIface == null) return false;
            Object privSvc = asIface.invoke(null, wrapped);
            if (privSvc == null) return false;

            String baseOp = connect ? "connect" : "disconnect";
            int callerUid = shizukuUid();
            IBinder pb = wrapService("package");
            List<AttributionSource> attrs = buildAttributionSources(callerUid, pb);
            if (Build.VERSION.SDK_INT >= 31 && !attrs.isEmpty()) {
                for (String mName : new String[]{baseOp + "WithAttribution", baseOp}) {
                    Method mAttr = findMethod(privSvc.getClass(), mName, BluetoothDevice.class, AttributionSource.class);
                    if (mAttr != null) {
                        for (AttributionSource attr : attrs) {
                            try {
                                Object r = mAttr.invoke(privSvc, dev, attr);
                                if (!(r instanceof Boolean) || (Boolean) r) return true;
                            } catch (Throwable ignored) {
                            }
                        }
                    }
                }
            }
            Method mPlain = findMethod(privSvc.getClass(), baseOp, BluetoothDevice.class);
            if (mPlain != null) {
                Object r = mPlain.invoke(privSvc, dev);
                return !(r instanceof Boolean) || (Boolean) r;
            }
        } catch (Throwable t) {
            Log.w(TAG, "shizuku bluetooth profile " + (connect ? "connect" : "disconnect") + " failed", t);
        }
        return false;
    }

    private static final class Api30ConnectBridge {
        static Boolean connect(IWifiManager svc, WifiConfiguration cfg, List<String> pkgs,
                               List<AttributionSource> attrs, long timeoutMs) {
            for (String pkg : pkgs) {
                CountDownLatch latch = new CountDownLatch(1);
                AtomicInteger failReason = new AtomicInteger(-1);
                IActionListener listener = new IActionListener.Stub() {
                    @Override
                    public void onSuccess() {
                        failReason.set(0);
                        latch.countDown();
                    }

                    @Override
                    public void onFailure(int reason) {
                        failReason.set(reason == 0 ? 1 : reason);
                        latch.countDown();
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
                boolean dispatched = false;
                if (Build.VERSION.SDK_INT >= 31) {
                    try {
                        svc.connect(cfg, -1, listener, pkg, extras);
                        dispatched = true;
                    } catch (Throwable t1) {
                        try {
                            svc.connect(cfg, -1, listener);
                            dispatched = true;
                        } catch (Throwable t2) {
                            dispatched = invokeReflective(svc, cfg, listener, pkg, extras);
                        }
                    }
                } else {
                    try {
                        svc.connect(cfg, -1, listener);
                        dispatched = true;
                    } catch (Throwable t1) {
                        dispatched = invokeReflective(svc, cfg, listener, pkg, extras);
                    }
                }
                if (!dispatched) continue;
                try {
                    boolean completed = latch.await(Math.max(500L, timeoutMs), TimeUnit.MILLISECONDS);
                    if (!completed) {
                        // ConnectHelper accepted the IPC; L2/L3 completion arrives via NetworkCallback.
                        return Boolean.TRUE;
                    }
                    if (failReason.get() != 0) {
                        Log.w(TAG, "shizuku Api30ConnectBridge onFailure reason=" + failReason.get()
                                + " pkg=" + pkg + " ssid=" + cfg.SSID + " hidden=" + cfg.hiddenSSID);
                    }
                    return failReason.get() == 0;
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return Boolean.TRUE;
                }
            }
            return null;
        }

        private static boolean invokeReflective(Object svc, WifiConfiguration cfg,
                                                IActionListener listener, String pkg, Bundle extras) {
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
    }
}
