// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.util.Log;

import java.io.Closeable;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Lightweight local Unix-domain socket bridge for CarPlay wired {@code iAP2} FunctionFS bulk
 * endpoints ({@code ep2} host-OUT, {@code ep1} device-IN).
 *
 * <p>Exposes abstract local socket {@value #SOCKET_NAME} strictly on-device so a future guest
 * {@code iap2d} transport or local diagnostic client can exchange raw iAP2 frames with the USB
 * FunctionFS interface without opening any network port.
 */
final class UsbIap2SocketRelay implements Closeable {
    private static final String TAG = "iDroidUsb";
    static final String SOCKET_NAME = "idroid-iap2";
    private static final int IO_BUF_SIZE = 16384;

    interface StatusListener {
        void onState(String state, long rxBytes, long txBytes);
    }

    private final File epInFile;  // device -> host (0x81)
    private final File epOutFile; // host -> device (0x02)
    private final StatusListener listener;

    private final AtomicBoolean running = new AtomicBoolean(false);
    private final AtomicBoolean closed = new AtomicBoolean(false);

    private volatile LocalServerSocket serverSocket;
    private volatile LocalSocket activeClient;
    private volatile FileInputStream epInStream;  // reads ep2
    private volatile FileOutputStream epOutStream; // writes ep1
    private volatile long rxBytes;
    private volatile long txBytes;

    UsbIap2SocketRelay(String mountDir, StatusListener listener) {
        this.epInFile = new File(mountDir, "ep1");
        this.epOutFile = new File(mountDir, "ep2");
        this.listener = listener;
    }

    void start() throws IOException {
        if (!running.compareAndSet(false, true)) return;
        if (!epInFile.canWrite() || !epOutFile.canRead()) {
            running.set(false);
            throw new IOException("iAP2 FunctionFS endpoints not accessible: "
                    + epInFile.getAbsolutePath() + " / " + epOutFile.getAbsolutePath());
        }
        serverSocket = new LocalServerSocket(SOCKET_NAME);
        epInStream = new FileInputStream(epOutFile);
        epOutStream = new FileOutputStream(epInFile);

        notifyState("listening");
        Thread acceptThread = new Thread(this::acceptLoop, "idroid-iap2-accept");
        acceptThread.setDaemon(true);
        acceptThread.start();

        Thread usbRxThread = new Thread(this::usbReadLoop, "idroid-iap2-rx");
        usbRxThread.setDaemon(true);
        usbRxThread.start();
    }

    private void acceptLoop() {
        try {
            LocalServerSocket srv = serverSocket;
            while (running.get() && srv != null) {
                LocalSocket client = srv.accept();
                LocalSocket prev = activeClient;
                activeClient = client;
                closeQuietly(prev);
                notifyState("client_connected");
                Log.i(TAG, "iAP2 local socket client connected: @" + SOCKET_NAME);
                Thread clientThread = new Thread(() -> clientReadLoop(client), "idroid-iap2-tx");
                clientThread.setDaemon(true);
                clientThread.start();
            }
        } catch (IOException e) {
            if (running.get()) {
                Log.w(TAG, "iAP2 local socket accept loop stopped: " + e.getMessage());
            }
        }
    }

    private void usbReadLoop() {
        byte[] buf = new byte[IO_BUF_SIZE];
        try {
            FileInputStream in = epInStream;
            while (running.get() && in != null) {
                int n = in.read(buf);
                if (n < 0) break;
                if (n == 0) continue;
                rxBytes += n;
                LocalSocket client = activeClient;
                if (client != null) {
                    try {
                        OutputStream out = client.getOutputStream();
                        out.write(buf, 0, n);
                        out.flush();
                    } catch (IOException e) {
                        if (activeClient == client) {
                            activeClient = null;
                            notifyState("listening");
                        }
                        closeQuietly(client);
                    }
                }
            }
        } catch (IOException e) {
            if (running.get()) {
                Log.w(TAG, "iAP2 USB read loop ended: " + e.getMessage());
            }
        } finally {
            close();
        }
    }

    private void clientReadLoop(LocalSocket client) {
        byte[] buf = new byte[IO_BUF_SIZE];
        try {
            InputStream in = client.getInputStream();
            while (running.get() && activeClient == client) {
                int n = in.read(buf);
                if (n < 0) break;
                if (n == 0) continue;
                FileOutputStream out = epOutStream;
                if (out != null) {
                    out.write(buf, 0, n);
                    out.flush();
                    txBytes += n;
                }
            }
        } catch (IOException e) {
            if (running.get()) {
                Log.d(TAG, "iAP2 local socket client closed: " + e.getMessage());
            }
        } finally {
            if (activeClient == client) {
                activeClient = null;
                notifyState("listening");
            }
            closeQuietly(client);
        }
    }

    private void notifyState(String state) {
        if (listener != null) {
            listener.onState(state, rxBytes, txBytes);
        }
    }

    private static void closeQuietly(Closeable c) {
        if (c == null) return;
        try { c.close(); } catch (IOException ignored) {}
    }

    @Override
    public void close() {
        if (!closed.compareAndSet(false, true)) return;
        running.set(false);
        closeQuietly(activeClient);
        activeClient = null;
        closeQuietly(serverSocket);
        serverSocket = null;
        closeQuietly(epInStream);
        epInStream = null;
        closeQuietly(epOutStream);
        epOutStream = null;
        notifyState("stopped");
    }
}
