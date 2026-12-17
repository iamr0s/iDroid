// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * Pure Java codec for the Apple USB Multiplexor ({@code usbmuxd}) wire protocol.
 *
 * <p>Matches {@code libimobiledevice/usbmuxd} {@code src/device.c}:
 * <ul>
 *   <li>{@link #PROTO_VERSION} (0): 8-byte header ({@code protocol, length}) + 12-byte version body
 *       ({@code major, minor, padding}).</li>
 *   <li>v2 {@link #PROTO_SETUP} (2) / {@link #PROTO_TCP} (6): 16-byte header
 *       ({@code protocol, length, magic=0xFEEDFACE, txSeq, rxSeq}) followed by payload or 20-byte TCP header.</li>
 *   <li>v1 fallback: 8-byte header ({@code protocol, length}) followed by 20-byte TCP header.</li>
 * </ul>
 */
public final class UsbMuxProtocol {
    public static final int PROTO_VERSION = 0;
    public static final int PROTO_CONTROL = 1;
    public static final int PROTO_SETUP   = 2;
    public static final int PROTO_TCP     = 6;

    public static final int MAGIC_V2 = 0xFEEDFACE;
    public static final int HEADER_V1_LEN = 8;
    public static final int HEADER_V2_LEN = 16;
    public static final int VERSION_BODY_LEN = 12;
    public static final int TCP_HEADER_LEN = 20;
    public static final int MAX_PACKET_LEN = 65536;

    public static final int TCP_FIN = 0x01;
    public static final int TCP_SYN = 0x02;
    public static final int TCP_RST = 0x04;
    public static final int TCP_PSH = 0x08;
    public static final int TCP_ACK = 0x10;

    public static final class Packet {
        public final int protocol;
        public final int totalLength;
        public final int version;
        public final int txSeq;
        public final int rxSeq;
        public final byte[] body;

        Packet(int protocol, int totalLength, int version, int txSeq, int rxSeq, byte[] body) {
            this.protocol = protocol;
            this.totalLength = totalLength;
            this.version = version;
            this.txSeq = txSeq;
            this.rxSeq = rxSeq;
            this.body = body;
        }
    }

    public static final class TcpSegment {
        public final int srcPort;
        public final int dstPort;
        public final long seq;
        public final long ack;
        public final int flags;
        public final int window;
        public final byte[] payload;

        TcpSegment(int srcPort, int dstPort, long seq, long ack, int flags, int window, byte[] payload) {
            this.srcPort = srcPort;
            this.dstPort = dstPort;
            this.seq = seq;
            this.ack = ack;
            this.flags = flags;
            this.window = window;
            this.payload = payload;
        }
    }

    private UsbMuxProtocol() {}

    public static Packet decode(byte[] buf, int offset, int len, int activeVersion) {
        if (buf == null || len < HEADER_V1_LEN || offset < 0 || offset + len > buf.length) {
            return null;
        }
        ByteBuffer bb = ByteBuffer.wrap(buf, offset, len).order(ByteOrder.BIG_ENDIAN);
        int protocol = bb.getInt();
        int totalLen = bb.getInt();
        if (totalLen < HEADER_V1_LEN || totalLen > MAX_PACKET_LEN || totalLen > len) {
            return null;
        }

        int hdrLen = HEADER_V1_LEN;
        int pktVersion = 1;
        int txSeq = 0;
        int rxSeq = 0;

        if (protocol != PROTO_VERSION && activeVersion >= 2 && totalLen >= HEADER_V2_LEN) {
            int magic = bb.getInt();
            if (magic == MAGIC_V2) {
                pktVersion = 2;
                hdrLen = HEADER_V2_LEN;
                txSeq = bb.getShort() & 0xFFFF;
                rxSeq = bb.getShort() & 0xFFFF;
            }
        }

        int bodyLen = totalLen - hdrLen;
        byte[] body = new byte[bodyLen];
        if (bodyLen > 0) {
            System.arraycopy(buf, offset + hdrLen, body, 0, bodyLen);
        }
        return new Packet(protocol, totalLen, pktVersion, txSeq, rxSeq, body);
    }

    public static int[] parseVersionBody(byte[] body) {
        if (body == null || body.length < VERSION_BODY_LEN) return null;
        ByteBuffer bb = ByteBuffer.wrap(body).order(ByteOrder.BIG_ENDIAN);
        return new int[]{bb.getInt(), bb.getInt(), bb.getInt()};
    }

    public static byte[] encodeVersion(int major, int minor) {
        ByteBuffer bb = ByteBuffer.allocate(HEADER_V1_LEN + VERSION_BODY_LEN).order(ByteOrder.BIG_ENDIAN);
        bb.putInt(PROTO_VERSION);
        bb.putInt(HEADER_V1_LEN + VERSION_BODY_LEN);
        bb.putInt(major);
        bb.putInt(minor);
        bb.putInt(0);
        return bb.array();
    }

    public static byte[] encodeSetup(byte[] payload, int txSeq, int rxSeq) {
        int plen = payload == null ? 0 : payload.length;
        int total = HEADER_V2_LEN + plen;
        ByteBuffer bb = ByteBuffer.allocate(total).order(ByteOrder.BIG_ENDIAN);
        bb.putInt(PROTO_SETUP);
        bb.putInt(total);
        bb.putInt(MAGIC_V2);
        bb.putShort((short) txSeq);
        bb.putShort((short) rxSeq);
        if (plen > 0) bb.put(payload);
        return bb.array();
    }

    public static TcpSegment parseTcp(byte[] body) {
        if (body == null || body.length < TCP_HEADER_LEN) return null;
        ByteBuffer bb = ByteBuffer.wrap(body).order(ByteOrder.BIG_ENDIAN);
        int srcPort = bb.getShort() & 0xFFFF;
        int dstPort = bb.getShort() & 0xFFFF;
        long seq = bb.getInt() & 0xFFFFFFFFL;
        long ack = bb.getInt() & 0xFFFFFFFFL;
        int dataOffByte = bb.get() & 0xFF;
        int hdrBytes = ((dataOffByte >>> 4) & 0x0F) * 4;
        if (hdrBytes < TCP_HEADER_LEN) hdrBytes = TCP_HEADER_LEN;
        if (hdrBytes > body.length) return null;
        int flags = bb.get() & 0xFF;
        int window = bb.getShort() & 0xFFFF;
        int payloadLen = body.length - hdrBytes;
        byte[] payload = new byte[payloadLen];
        if (payloadLen > 0) {
            System.arraycopy(body, hdrBytes, payload, 0, payloadLen);
        }
        return new TcpSegment(srcPort, dstPort, seq, ack, flags, window, payload);
    }

    public static byte[] encodeTcp(
            int version,
            int txSeq,
            int rxSeq,
            int srcPort,
            int dstPort,
            long seq,
            long ack,
            int flags,
            int window,
            byte[] payload,
            int payloadOff,
            int payloadLen) {
        int hdrLen = (version >= 2) ? HEADER_V2_LEN : HEADER_V1_LEN;
        int total = hdrLen + TCP_HEADER_LEN + payloadLen;
        ByteBuffer bb = ByteBuffer.allocate(total).order(ByteOrder.BIG_ENDIAN);
        bb.putInt(PROTO_TCP);
        bb.putInt(total);
        if (version >= 2) {
            bb.putInt(MAGIC_V2);
            bb.putShort((short) txSeq);
            bb.putShort((short) rxSeq);
        }
        bb.putShort((short) srcPort);
        bb.putShort((short) dstPort);
        bb.putInt((int) (seq & 0xFFFFFFFFL));
        bb.putInt((int) (ack & 0xFFFFFFFFL));
        bb.put((byte) 0x50); // data offset = 5 (20 bytes)
        bb.put((byte) (flags & 0xFF));
        bb.putShort((short) Math.max(0, Math.min(window, 0xFFFF)));
        bb.putShort((short) 0); // checksum (unused over USB mux)
        bb.putShort((short) 0); // urgent pointer
        if (payloadLen > 0) {
            bb.put(payload, payloadOff, payloadLen);
        }
        return bb.array();
    }
}
