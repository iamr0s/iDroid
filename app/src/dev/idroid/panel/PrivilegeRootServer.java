// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.annotation.SuppressLint;
import android.app.ContentProviderHolder;
import android.app.IActivityManager;
import android.content.AttributionSource;
import android.content.ContentProviderNative;
import android.content.Context;
import android.content.IContentProvider;
import android.os.Binder;
import android.os.Build;
import android.os.Bundle;
import android.os.IBinder;
import android.os.IInterface;
import android.os.Looper;
import android.os.Parcel;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.system.Os;
import android.util.Log;

import java.lang.reflect.Field;
import java.lang.reflect.Method;

/**
 * Unified UID-0 Binder server shared by both Direct Root ({@code su -> app_process}) and
 * Shizuku ROOT ({@code Shizuku.bindUserService}).
 *
 * <p>Provides {@code <0.3ms} pure Binder forwarding ({@link #CODE_TRANSACT_REMOTE} using
 * {@link Parcel#appendFrom}) and extensible UID-0 kernel operations (such as ConfigFS /
 * FunctionFS USB Gadget setup in {@link UsbGadgetController}) with automatic teardown when
 * the client app process exits.
 */
@SuppressLint({"PrivateApi", "NewApi", "SoonBlockedPrivateApi", "BlockedPrivateApi", "DiscouragedPrivateApi"})
public final class PrivilegeRootServer extends Binder {
    private static final String TAG = "iDroidPriv";
    static final String DESCRIPTOR = "dev.idroid.panel.IPrivilegeRootServer";

    static final int CODE_PING = IBinder.FIRST_CALL_TRANSACTION;               // 1
    static final int CODE_TRANSACT_REMOTE = IBinder.FIRST_CALL_TRANSACTION + 1; // 2
    static final int CODE_USB_ENABLE = IBinder.FIRST_CALL_TRANSACTION + 2;      // 3
    static final int CODE_USB_DISABLE = IBinder.FIRST_CALL_TRANSACTION + 3;     // 4
    static final int CODE_USB_ROLE_NCM = IBinder.FIRST_CALL_TRANSACTION + 4;    // 5
    static final int CODE_USB_STATUS = IBinder.FIRST_CALL_TRANSACTION + 5;      // 6
    static final int CODE_DESTROY = 16777115; // Shizuku UserService destroy transaction

    interface ExtensionHandler {
        boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException;
        void onCleanup();
    }

    private static volatile ExtensionHandler extensionHandler;

    static void setExtensionHandler(ExtensionHandler handler) {
        extensionHandler = handler;
    }

    /** Public no-arg constructor required by Shizuku UserService. */
    public PrivilegeRootServer() {
        attachInterface(null, DESCRIPTOR);
        initUsbExtensionIfPresent();
    }

    /** Optional Context constructor supported by Shizuku UserService v13+. */
    public PrivilegeRootServer(Context context) {
        this();
    }

    private static void initUsbExtensionIfPresent() {
        if (extensionHandler != null) return;
        try {
            Class<?> cls = Class.forName("dev.idroid.panel.UsbGadgetController");
            Object inst = cls.getDeclaredConstructor().newInstance();
            if (inst instanceof ExtensionHandler) {
                extensionHandler = (ExtensionHandler) inst;
            }
        } catch (Throwable ignored) {
        }
    }

    @Override
    protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        if (code == INTERFACE_TRANSACTION) {
            if (reply != null) reply.writeString(DESCRIPTOR);
            return true;
        }
        if (code == CODE_DESTROY) {
            cleanupAndExit();
            if (reply != null) reply.writeNoException();
            return true;
        }
        if (code == CODE_PING) {
            data.enforceInterface(DESCRIPTOR);
            if (reply != null) {
                reply.writeNoException();
                reply.writeInt(Os.getuid());
                reply.writeInt(Os.getpid());
            }
            return true;
        }
        if (code == CODE_TRANSACT_REMOTE) {
            data.enforceInterface(DESCRIPTOR);
            IBinder target = data.readStrongBinder();
            int targetCode = data.readInt();
            int targetFlags = data.readInt();
            if (target == null) {
                throw new RemoteException("null target binder");
            }
            Parcel targetData = Parcel.obtain();
            try {
                int pos = data.dataPosition();
                int avail = data.dataAvail();
                if (avail > 0) {
                    targetData.appendFrom(data, pos, avail);
                }
                long ident = Binder.clearCallingIdentity();
                try {
                    return target.transact(targetCode, targetData, reply, targetFlags);
                } finally {
                    Binder.restoreCallingIdentity(ident);
                }
            } finally {
                targetData.recycle();
            }
        }
        ExtensionHandler ext = extensionHandler;
        if (ext != null && ext.onTransact(code, data, reply, flags)) {
            return true;
        }
        return super.onTransact(code, data, reply, flags);
    }

    private void cleanup() {
        ExtensionHandler ext = extensionHandler;
        if (ext != null) {
            try {
                ext.onCleanup();
            } catch (Throwable t) {
                Log.w(TAG, "extension cleanup failed", t);
            }
        }
    }

    private void cleanupAndExit() {
        cleanup();
        new Thread(() -> {
            try { Thread.sleep(30); } catch (InterruptedException ignored) { }
            System.exit(0);
        }, "priv-exit").start();
    }

    /**
     * Entry point for Direct Root mode:
     * {@code CLASSPATH=<apk> /system/bin/app_process /system/bin --nice-name=idroid-priv
     * dev.idroid.panel.PrivilegeRootServer <authority> <userId> <token>}
     */
    public static void main(String[] args) {
        if (args == null || args.length < 3) {
            System.err.println("PrivilegeRootServer: expected <authority> <userId> <token>");
            System.exit(2);
            return;
        }
        final String authority = args[0];
        final int userId;
        try {
            userId = Integer.parseInt(args[1]);
        } catch (NumberFormatException e) {
            System.exit(2);
            return;
        }
        final String token = args[2];

        try {
            if (Looper.getMainLooper() == null) {
                Looper.prepareMainLooper();
            }
        } catch (Throwable ignored) {
        }

        final PrivilegeRootServer server = new PrivilegeRootServer();
        Runtime.getRuntime().addShutdownHook(new Thread(server::cleanup, "priv-shutdown"));

        IBinder clientLife = deliverBinderToApp(authority, userId, token, server);
        if (clientLife == null) {
            Log.e(TAG, "Direct Root handshake failed; exiting");
            server.cleanup();
            System.exit(3);
            return;
        }
        try {
            clientLife.linkToDeath(() -> {
                Log.i(TAG, "Client app process died; cleaning up UID-0 server");
                server.cleanup();
                System.exit(0);
            }, 0);
        } catch (RemoteException e) {
            server.cleanup();
            System.exit(0);
            return;
        }

        Log.i(TAG, "Direct Root server active (uid=" + Os.getuid() + " pid=" + Os.getpid() + ")");
        Looper.loop();
    }

    private static IBinder deliverBinderToApp(String authority, int userId, String token, IBinder server) {
        IBinder amRaw = ServiceManager.getService("activity");
        if (amRaw == null) return null;
        IActivityManager am = IActivityManager.Stub.asInterface(amRaw);
        if (am == null) return null;
        Binder holderToken = new Binder();
        try {
            ContentProviderHolder holder = null;
            try {
                holder = am.getContentProviderExternal(authority, userId, holderToken, "*idroid-priv*");
            } catch (Throwable t) {
                for (Method m : am.getClass().getMethods()) {
                    if ("getContentProviderExternal".equals(m.getName()) && m.getParameterTypes().length == 3) {
                        holder = (ContentProviderHolder) m.invoke(am, authority, userId, holderToken);
                        break;
                    }
                }
            }
            if (holder == null) return null;
            IBinder provRaw = null;
            try {
                if (holder.provider != null) provRaw = holder.provider.asBinder();
            } catch (Throwable t) {
                Field f = holder.getClass().getField("provider");
                Object p = f.get(holder);
                if (p instanceof IInterface) provRaw = ((IInterface) p).asBinder();
            }
            if (provRaw == null) return null;
            IContentProvider prov = ContentProviderNative.asInterface(provRaw);
            if (prov == null) return null;

            Bundle extras = new Bundle();
            extras.putBinder(PrivilegeBinderProvider.KEY_SERVER_BINDER, server);
            Bundle reply = null;
            if (Build.VERSION.SDK_INT >= 31) {
                try {
                    AttributionSource.Builder b = new AttributionSource.Builder(Os.getuid());
                    b.setPackageName("root");
                    if (Build.VERSION.SDK_INT >= 34) {
                        b.setPid(-1);
                    }
                    reply = prov.call(b.build(), authority, PrivilegeBinderProvider.METHOD_REGISTER, token, extras);
                } catch (Throwable ignored) {
                }
            }
            if (reply == null) {
                try {
                    reply = (Build.VERSION.SDK_INT >= 29)
                            ? prov.call("root", authority, PrivilegeBinderProvider.METHOD_REGISTER, token, extras)
                            : prov.call("root", PrivilegeBinderProvider.METHOD_REGISTER, token, extras);
                } catch (Throwable ignored) {
                }
            }
            return reply != null ? reply.getBinder(PrivilegeBinderProvider.KEY_CLIENT_LIFE) : null;
        } catch (Throwable t) {
            Log.e(TAG, "deliverBinderToApp failed", t);
            return null;
        } finally {
            try {
                am.removeContentProviderExternal("*idroid-priv*", holderToken);
            } catch (Throwable ignored) {
            }
        }
    }
}
