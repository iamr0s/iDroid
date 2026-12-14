// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.ParcelFileDescriptor;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;

import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

/**
 * Private app-sandbox Unix socket bridge ({@code <home>/usbmux.sock}) passing FunctionFS
 * {@code ep1}/{@code ep2} descriptors via {@code SCM_RIGHTS} from {@link UsbGadgetController}
 * directly to {@code ikernel} ({@code kernel/usbmux.cpp}).
 */
final class UsbMuxLink {
    private static final String TAG = "iDroidUsbMux";
    static final String ENABLED = "usb_passthrough";

    interface ResultCallback {
        void onComplete(boolean ok, String error);
    }

    private static final Object LOCK = new Object();
    private static UsbMuxLink instance;

    private final Context appContext;
    private final File socketFile;
    private FileDescriptor listenFd;
    private LocalServerSocket serverSocket;
    private LocalSocket kernelClient;
    private ParcelFileDescriptor[] activeEndpoints;
    private volatile boolean closed;
    private volatile boolean gadgetEnabled;

    private UsbMuxLink(Context context, File socketFile) {
        this.appContext = context.getApplicationContext();
        this.socketFile = socketFile;
    }

    static File socketPath(Context c) {
        return new File(Kernel.home(c), "usbmux.sock");
    }

    static boolean isPreferenceEnabled(Context c) {
        return c.getSharedPreferences("panel", Context.MODE_PRIVATE).getBoolean(ENABLED, false);
    }

    static boolean isActive() {
        synchronized (LOCK) {
            return instance != null && instance.gadgetEnabled;
        }
    }

    static void start(Context c) {
        Context app = c.getApplicationContext();
        HostPrivilege.init(app);
        File target = socketPath(app);
        UsbMuxLink current;
        synchronized (LOCK) {
            if (instance != null && !instance.closed && instance.socketFile.equals(target)) {
                current = instance;
            } else {
                if (instance != null) {
                    instance.closeInternal();
                }
                current = new UsbMuxLink(app, target);
                if (!current.startServer()) {
                    return;
                }
                instance = current;
            }
        }
        if (isPreferenceEnabled(app)) {
            current.applyPassthroughAsync(true, null);
        }
    }

    static void stop() {
        UsbMuxLink old;
        synchronized (LOCK) {
            old = instance;
            instance = null;
        }
        if (old != null) {
            old.closeInternal();
        }
    }

    static void setEnabled(Context c, boolean enable, ResultCallback callback) {
        Context app = c.getApplicationContext();
        app.getSharedPreferences("panel", Context.MODE_PRIVATE)
                .edit()
                .putBoolean(ENABLED, enable)
                .apply();
        start(app);
        UsbMuxLink link;
        synchronized (LOCK) {
            link = instance;
        }
        if (link == null) {
            if (callback != null) callback.onComplete(!enable, "socket_unavailable");
            return;
        }
        link.applyPassthroughAsync(enable, callback);
    }

    private boolean startServer() {
        socketFile.delete();
        LocalSocket binder = new LocalSocket(LocalSocket.SOCKET_STREAM);
        try {
            binder.bind(new LocalSocketAddress(socketFile.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            Os.chmod(socketFile.getPath(), 0600);
            FileDescriptor dup = Os.dup(binder.getFileDescriptor());
            Os.listen(dup, 4);
            this.listenFd = dup;
            this.serverSocket = new LocalServerSocket(dup);
        } catch (IOException | ErrnoException e) {
            Log.w(TAG, "Cannot bind usbmux.sock", e);
            try { binder.close(); } catch (IOException ignored) { }
            return false;
        } finally {
            try { binder.close(); } catch (IOException ignored) { }
        }

        Thread acceptThread = new Thread(this::acceptLoop, "idroid-usbmux-accept");
        acceptThread.setDaemon(true);
        acceptThread.start();
        return true;
    }

    private void acceptLoop() {
        while (!closed) {
            LocalSocket accepted;
            try {
                accepted = serverSocket.accept();
            } catch (IOException e) {
                if (!closed) Log.w(TAG, "usbmux.sock accept stopped", e);
                break;
            }
            synchronized (LOCK) {
                closeClientQuietly(kernelClient);
                kernelClient = accepted;
                if (gadgetEnabled && activeEndpoints != null) {
                    sendEndpointsLocked(accepted, activeEndpoints);
                }
            }
        }
    }

    private void applyPassthroughAsync(boolean enable, ResultCallback callback) {
        if (enable) {
            synchronized (LOCK) {
                if (closed) {
                    if (callback != null) callback.onComplete(false, "closed");
                    return;
                }
                if (gadgetEnabled && activeEndpoints != null) {
                    if (callback != null) callback.onComplete(true, null);
                    return;
                }
            }
            HostPrivilege.enableUsbMuxGadgetAsync(appContext, UsbGadgetController.DEFAULT_GUEST_UDID, false,
                    (eps, error) -> {
                        if (eps == null || eps.length < 2 || eps[0] == null || eps[1] == null) {
                            synchronized (LOCK) {
                                gadgetEnabled = false;
                            }
                            if (callback != null) callback.onComplete(false, error != null ? error : "enable_failed");
                            return;
                        }
                        synchronized (LOCK) {
                            if (closed || !isPreferenceEnabled(appContext)) {
                                for (ParcelFileDescriptor pfd : eps) {
                                    if (pfd != null) {
                                        try { pfd.close(); } catch (IOException ignored) { }
                                    }
                                }
                                HostPrivilege.disableUsbMuxGadgetAsync(appContext, null);
                                if (callback != null) callback.onComplete(false, "cancelled");
                                return;
                            }
                            closeEndpointsLocked();
                            activeEndpoints = eps;
                            gadgetEnabled = true;
                            if (kernelClient != null) {
                                sendEndpointsLocked(kernelClient, eps);
                            }
                        }
                        if (callback != null) callback.onComplete(true, null);
                    });
        } else {
            synchronized (LOCK) {
                notifyStopAndCloseEndpointsLocked();
            }
            HostPrivilege.disableUsbMuxGadgetAsync(appContext, () -> {
                if (callback != null) callback.onComplete(true, null);
            });
        }
    }

    private void sendEndpointsLocked(LocalSocket client, ParcelFileDescriptor[] eps) {
        try {
            client.setFileDescriptorsForSend(new FileDescriptor[]{
                    eps[0].getFileDescriptor(),
                    eps[1].getFileDescriptor()
            });
            OutputStream out = client.getOutputStream();
            out.write("IDUM".getBytes(StandardCharsets.US_ASCII));
            out.flush();
        } catch (IOException e) {
            Log.w(TAG, "Failed passing FunctionFS ep1/ep2 over SCM_RIGHTS", e);
        } finally {
            client.setFileDescriptorsForSend(null);
        }
    }

    private void notifyStopAndCloseEndpointsLocked() {
        gadgetEnabled = false;
        if (kernelClient != null) {
            try {
                OutputStream out = kernelClient.getOutputStream();
                out.write("STOP".getBytes(StandardCharsets.US_ASCII));
                out.flush();
            } catch (IOException ignored) {
            }
        }
        closeEndpointsLocked();
    }

    private void closeEndpointsLocked() {
        if (activeEndpoints != null) {
            for (ParcelFileDescriptor pfd : activeEndpoints) {
                if (pfd != null) {
                    try { pfd.close(); } catch (IOException ignored) { }
                }
            }
            activeEndpoints = null;
        }
    }

    private static void closeClientQuietly(LocalSocket s) {
        if (s != null) {
            try { s.close(); } catch (IOException ignored) { }
        }
    }

    private void closeInternal() {
        synchronized (LOCK) {
            if (closed) return;
            closed = true;
            boolean wasEnabled = gadgetEnabled;
            notifyStopAndCloseEndpointsLocked();
            if (wasEnabled) {
                HostPrivilege.disableUsbMuxGadgetAsync(appContext, null);
            }
            closeClientQuietly(kernelClient);
            kernelClient = null;
            if (serverSocket != null) {
                try { serverSocket.close(); } catch (IOException ignored) { }
                serverSocket = null;
            }
            if (listenFd != null && listenFd.valid()) {
                try { Os.shutdown(listenFd, OsConstants.SHUT_RDWR); } catch (ErrnoException ignored) { }
                try { Os.close(listenFd); } catch (ErrnoException ignored) { }
                listenFd = null;
            }
            socketFile.delete();
        }
    }
}
