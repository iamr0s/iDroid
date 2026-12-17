// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.util.Log;

import java.io.Closeable;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Lightweight bidirectional {@code usbmux} framing relay bridging FunctionFS bulk endpoints
 * ({@code ep2} host-OUT, {@code ep1} host-IN) to iDroid guest services on {@code 127.0.0.1} only.
 *
 * <p>Security boundary: TCP forwarding is strictly pinned to {@code 127.0.0.1} (loopback);
 * {@code lockdownd} (port 62078) and dynamic guest ports are never opened to Wi-Fi/LAN.
 */
final class UsbMuxRelay implements Closeable {
    private static final String TAG = "iDroidUsb";
    private static final int LOCKDOWN_PORT = 62078;
    private static final int DEFAULT_WINDOW = 512; // usbmux wire window is shifted << 8 (512 * 256 = 128 KiB)
    private static final int MAX_TCP_PAYLOAD = 16000;
    private static final int CONNECT_TIMEOUT_MS = 3000;

    interface StatusListener {
        void onState(String state, int activeSessions, long lastRxBytes, long lastTxBytes);
    }

    private final File epInFile;  // device -> host (0x81)
    private final File epOutFile; // host -> device (0x02)
    private final StatusListener listener;

    private final AtomicBoolean running = new AtomicBoolean(false);
    private final AtomicBoolean closed = new AtomicBoolean(false);
    private final AtomicInteger muxVersion = new AtomicInteger(2);
    private final AtomicInteger txSeq = new AtomicInteger(0);
    private final AtomicInteger rxSeq = new AtomicInteger(0xFFFF);

    private final Object writeLock = new Object();
    private final Map<Long, TcpSession> sessions = new ConcurrentHashMap<>();
    private final ExecutorService workers = Executors.newCachedThreadPool(r -> {
        Thread t = new Thread(r, "idroid-usbmux-io");
        t.setDaemon(true);
        return t;
    });

    private volatile FileInputStream inStream;  // reads ep2 (host -> device)
    private volatile FileOutputStream outStream; // writes ep1 (device -> host)
    private volatile Thread readerThread;
    private volatile long rxBytes;
    private volatile long txBytes;

    UsbMuxRelay(String mountDir, StatusListener listener) {
        this.epInFile = new File(mountDir, "ep1");
        this.epOutFile = new File(mountDir, "ep2");
        this.listener = listener;
    }

    void start() throws IOException {
        if (!running.compareAndSet(false, true)) return;
        if (!epInFile.canWrite() || !epOutFile.canRead()) {
            running.set(false);
            throw new IOException("FunctionFS bulk endpoints not accessible: "
                    + epInFile.getAbsolutePath() + " / " + epOutFile.getAbsolutePath());
        }
        inStream = new FileInputStream(epOutFile);
        outStream = new FileOutputStream(epInFile);
        notifyState("waiting_host");

        readerThread = new Thread(this::readLoop, "idroid-usbmux-rx");
        readerThread.setDaemon(true);
        readerThread.start();
    }

    private void readLoop() {
        byte[] buf = new byte[UsbMuxProtocol.MAX_PACKET_LEN];
        int buffered = 0;
        int eshutdownRetries = 0;
        try {
            while (running.get()) {
                FileInputStream in = inStream;
                if (in == null) break;
                int n;
                try {
                    n = in.read(buf, buffered, buf.length - buffered);
                    eshutdownRetries = 0;
                } catch (IOException ioe) {
                    String msg = ioe.getMessage();
                    if (running.get() && msg != null && (msg.contains("errno 108") || msg.contains("shutdown"))
                            && eshutdownRetries < 20) {
                        eshutdownRetries++;
                        try { Thread.sleep(50); } catch (InterruptedException ie) { break; }
                        continue;
                    }
                    throw ioe;
                }
                if (n < 0) break;
                if (n == 0) continue;
                rxBytes += n;
                buffered += n;

                int offset = 0;
                while (buffered - offset >= UsbMuxProtocol.HEADER_V1_LEN) {
                    int totalLen = ((buf[offset + 4] & 0xFF) << 24)
                            | ((buf[offset + 5] & 0xFF) << 16)
                            | ((buf[offset + 6] & 0xFF) << 8)
                            | (buf[offset + 7] & 0xFF);
                    if (totalLen < UsbMuxProtocol.HEADER_V1_LEN || totalLen > UsbMuxProtocol.MAX_PACKET_LEN) {
                        Log.w(TAG, "usbmux invalid packet length=" + totalLen + "; resetting buffer");
                        buffered = 0;
                        offset = 0;
                        break;
                    }
                    if (buffered - offset < totalLen) {
                        break;
                    }
                    UsbMuxProtocol.Packet pkt = UsbMuxProtocol.decode(buf, offset, totalLen, muxVersion.get());
                    offset += totalLen;
                    if (pkt != null) {
                        handlePacket(pkt);
                    }
                }
                if (offset > 0) {
                    int rem = buffered - offset;
                    if (rem > 0) {
                        System.arraycopy(buf, offset, buf, 0, rem);
                    }
                    buffered = rem;
                }
            }
        } catch (Throwable t) {
            if (running.get()) {
                Log.w(TAG, "usbmux read loop ended: " + t.getMessage());
            }
        } finally {
            close();
        }
    }

    private void handlePacket(UsbMuxProtocol.Packet pkt) {
        if (pkt.version >= 2) {
            rxSeq.set(pkt.txSeq & 0xFFFF);
        }
        switch (pkt.protocol) {
            case UsbMuxProtocol.PROTO_VERSION: {
                int[] ver = UsbMuxProtocol.parseVersionBody(pkt.body);
                int peerMajor = (ver != null && ver[0] >= 1) ? Math.min(ver[0], 2) : 2;
                muxVersion.set(peerMajor);
                txSeq.set(0);
                rxSeq.set(0xFFFF);
                writeRaw(UsbMuxProtocol.encodeVersion(peerMajor, 0));
                if (peerMajor >= 2) {
                    notifyState("handshake");
                } else {
                    notifyState("connected");
                }
                Log.i(TAG, "usbmux VERSION negotiated: v" + peerMajor + ".0");
                break;
            }
            case UsbMuxProtocol.PROTO_SETUP:
                notifyState("connected");
                break;
            case UsbMuxProtocol.PROTO_CONTROL:
                break;
            case UsbMuxProtocol.PROTO_TCP: {
                UsbMuxProtocol.TcpSegment seg = UsbMuxProtocol.parseTcp(pkt.body);
                if (seg != null) {
                    handleTcpSegment(seg);
                }
                break;
            }
            default:
                Log.d(TAG, "usbmux ignoring unknown protocol=" + pkt.protocol);
                break;
        }
    }

    private void handleTcpSegment(UsbMuxProtocol.TcpSegment seg) {
        long key = sessionKey(seg.srcPort, seg.dstPort);
        boolean syn = (seg.flags & UsbMuxProtocol.TCP_SYN) != 0;
        boolean ack = (seg.flags & UsbMuxProtocol.TCP_ACK) != 0;
        boolean fin = (seg.flags & UsbMuxProtocol.TCP_FIN) != 0;
        boolean rst = (seg.flags & UsbMuxProtocol.TCP_RST) != 0;

        if (rst) {
            TcpSession removed = sessions.remove(key);
            if (removed != null) removed.closeQuietly();
            notifyState("connected");
            return;
        }

        if (syn && !ack) {
            if (!isAllowedLoopbackPort(seg.dstPort)) {
                sendTcp(seg.dstPort, seg.srcPort, 0, seg.seq + 1, UsbMuxProtocol.TCP_RST | UsbMuxProtocol.TCP_ACK, null, 0, 0);
                return;
            }
            TcpSession prev = sessions.remove(key);
            if (prev != null) prev.closeQuietly();

            TcpSession s = new TcpSession(key, seg.srcPort, seg.dstPort, seg.seq + 1);
            sessions.put(key, s);
            notifyState("connected");
            workers.execute(() -> connectSession(s));
            return;
        }

        TcpSession s = sessions.get(key);
        if (s == null) {
            if (!fin) {
                sendTcp(seg.dstPort, seg.srcPort, seg.ack, seg.seq + Math.max(1, seg.payload.length),
                        UsbMuxProtocol.TCP_RST | UsbMuxProtocol.TCP_ACK, null, 0, 0);
            }
            return;
        }

        if (seg.payload.length > 0) {
            s.clientAck = (seg.seq + seg.payload.length) & 0xFFFFFFFFL;
            try {
                OutputStream out = s.socketOut;
                if (out != null) {
                    out.write(seg.payload);
                    out.flush();
                    sendTcp(s.dstPort, s.srcPort, s.serverSeq, s.clientAck, UsbMuxProtocol.TCP_ACK, null, 0, 0);
                }
            } catch (IOException e) {
                closeSessionWithRst(s);
                return;
            }
        }

        if (fin) {
            s.clientAck = (s.clientAck + 1) & 0xFFFFFFFFL;
            sendTcp(s.dstPort, s.srcPort, s.serverSeq, s.clientAck,
                    UsbMuxProtocol.TCP_FIN | UsbMuxProtocol.TCP_ACK, null, 0, 0);
            sessions.remove(key);
            s.closeQuietly();
            notifyState("connected");
        }
    }

    private void connectSession(TcpSession s) {
        try {
            Socket sock = new Socket();
            sock.setTcpNoDelay(true);
            // Strictly loopback only — never expose lockdownd (62078) or guest ports to Wi-Fi/LAN.
            InetAddress loopback = InetAddress.getByName("127.0.0.1");
            sock.connect(new InetSocketAddress(loopback, s.dstPort), CONNECT_TIMEOUT_MS);
            if (!running.get() || sessions.get(s.key) != s) {
                sock.close();
                return;
            }
            s.socket = sock;
            s.socketOut = sock.getOutputStream();
            s.serverSeq = 1L;
            sendTcp(s.dstPort, s.srcPort, 0L, s.clientAck,
                    UsbMuxProtocol.TCP_SYN | UsbMuxProtocol.TCP_ACK, null, 0, 0);

            InputStream sockIn = sock.getInputStream();
            byte[] buf = new byte[MAX_TCP_PAYLOAD];
            while (running.get() && sessions.get(s.key) == s) {
                int n = sockIn.read(buf);
                if (n < 0) {
                    sendTcp(s.dstPort, s.srcPort, s.serverSeq, s.clientAck,
                            UsbMuxProtocol.TCP_FIN | UsbMuxProtocol.TCP_ACK, null, 0, 0);
                    break;
                }
                if (n > 0) {
                    sendTcp(s.dstPort, s.srcPort, s.serverSeq, s.clientAck,
                            UsbMuxProtocol.TCP_ACK, buf, 0, n);
                    s.serverSeq = (s.serverSeq + n) & 0xFFFFFFFFL;
                }
            }
        } catch (IOException e) {
            if (running.get()) {
                Log.d(TAG, "usbmux loopback 127.0.0.1:" + s.dstPort + " closed/refused: " + e.getMessage());
                sendTcp(s.dstPort, s.srcPort, s.serverSeq, s.clientAck,
                        UsbMuxProtocol.TCP_RST | UsbMuxProtocol.TCP_ACK, null, 0, 0);
            }
        } finally {
            sessions.remove(s.key);
            s.closeQuietly();
            notifyState("connected");
        }
    }

    private void closeSessionWithRst(TcpSession s) {
        sessions.remove(s.key);
        sendTcp(s.dstPort, s.srcPort, s.serverSeq, s.clientAck,
                UsbMuxProtocol.TCP_RST | UsbMuxProtocol.TCP_ACK, null, 0, 0);
        s.closeQuietly();
        notifyState("connected");
    }

    private void sendTcp(int srcPort, int dstPort, long seq, long ack, int flags,
                         byte[] payload, int off, int len) {
        int ver = muxVersion.get();
        int tx = (ver >= 2) ? (txSeq.getAndIncrement() & 0xFFFF) : 0;
        int rx = (ver >= 2) ? (rxSeq.get() & 0xFFFF) : 0;
        byte[] frame = UsbMuxProtocol.encodeTcp(
                ver, tx, rx, srcPort, dstPort, seq, ack, flags, DEFAULT_WINDOW, payload, off, len);
        writeRaw(frame);
    }

    private void writeRaw(byte[] data) {
        synchronized (writeLock) {
            FileOutputStream out = outStream;
            if (out == null || !running.get()) return;
            try {
                out.write(data);
                out.flush();
                txBytes += data.length;
            } catch (IOException e) {
                if (running.get()) {
                    Log.w(TAG, "usbmux write failed: " + e.getMessage());
                }
            }
        }
    }

    private static boolean isAllowedLoopbackPort(int port) {
        // Always allow lockdownd (62078) and valid unprivileged/dynamic loopback service ports
        // requested by lockdownd sessions on 127.0.0.1 only.
        return port == LOCKDOWN_PORT || (port >= 1024 && port <= 65535);
    }

    private static long sessionKey(int srcPort, int dstPort) {
        return (((long) srcPort & 0xFFFFL) << 16) | ((long) dstPort & 0xFFFFL);
    }

    private void notifyState(String state) {
        if (listener != null) {
            listener.onState(state, sessions.size(), rxBytes, txBytes);
        }
    }

    @Override
    public void close() {
        if (!closed.compareAndSet(false, true)) return;
        running.set(false);
        for (TcpSession s : sessions.values()) {
            s.closeQuietly();
        }
        sessions.clear();
        try { if (inStream != null) inStream.close(); } catch (IOException ignored) {}
        try { if (outStream != null) outStream.close(); } catch (IOException ignored) {}
        workers.shutdownNow();
        notifyState("stopped");
    }

    private static final class TcpSession {
        final long key;
        final int srcPort;
        final int dstPort;
        volatile long clientAck;
        volatile long serverSeq;
        volatile Socket socket;
        volatile OutputStream socketOut;

        TcpSession(long key, int srcPort, int dstPort, long initialClientAck) {
            this.key = key;
            this.srcPort = srcPort;
            this.dstPort = dstPort;
            this.clientAck = initialClientAck;
        }

        void closeQuietly() {
            Socket s = socket;
            socket = null;
            socketOut = null;
            if (s != null) {
                try { s.close(); } catch (IOException ignored) {}
            }
        }
    }
}
