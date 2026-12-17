// SPDX-License-Identifier: GPL-3.0-or-later

import dev.idroid.panel.UsbFunctionFsDescriptors;
import dev.idroid.panel.UsbMuxProtocol;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;

/** Host JVM unit test verifying FunctionFS descriptors and usbmux framing. */
public final class UsbBridgeHostTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    public static void main(String[] args) {
        testDescriptors();
        testUsbMuxProtocol();
        System.out.println("PASS: UsbBridgeHostTest (descriptors + usbmux v2)");
    }

    private static void testDescriptors() {
        byte[] mux = UsbFunctionFsDescriptors.descriptors(UsbFunctionFsDescriptors.MODE_USBMUX);
        ByteBuffer mbb = ByteBuffer.wrap(mux).order(ByteOrder.LITTLE_ENDIAN);
        check(mbb.getInt(0) == 3, "usbmux FunctionFS v2 magic");
        check(mbb.getInt(4) == mux.length, "usbmux length header");
        check(mbb.getInt(12) == 4 && mbb.getInt(16) == 4 && mbb.getInt(20) == 6,
                "usbmux FS/HS/SS descriptor counts");
        // MI_00 placeholder PTP interface at offset 24: [9,4,0,0,0, 0x06, 0x01, 0x01, 2]
        check((mux[26] & 0xFF) == 0 && (mux[28] & 0xFF) == 0
                && (mux[29] & 0xFF) == 0x06 && (mux[30] & 0xFF) == 0x01 && (mux[31] & 0xFF) == 0x01,
                "usbmux MI_00 PTP placeholder");
        // MI_01 Apple USB Multiplexor interface at offset 33: [9,4,1,0,2, 0xFF, 0xFE, 0x02, 1]
        check((mux[35] & 0xFF) == 1 && (mux[37] & 0xFF) == 2
                && (mux[38] & 0xFF) == 0xFF && (mux[39] & 0xFF) == 0xFE && (mux[40] & 0xFF) == 0x02,
                "usbmux MI_01 class/subclass/protocol");

        byte[] muxStr = UsbFunctionFsDescriptors.strings(UsbFunctionFsDescriptors.MODE_USBMUX);
        ByteBuffer msbb = ByteBuffer.wrap(muxStr).order(ByteOrder.LITTLE_ENDIAN);
        check(msbb.getInt(0) == 2 && msbb.getInt(8) == 2, "usbmux strings magic and count=2");

        byte[] ph = UsbFunctionFsDescriptors.descriptors(UsbFunctionFsDescriptors.MODE_PLACEHOLDER);
        ByteBuffer phbb = ByteBuffer.wrap(ph).order(ByteOrder.LITTLE_ENDIAN);
        check(phbb.getInt(0) == 3, "placeholder FunctionFS v2 magic");
        check(phbb.getInt(4) == ph.length, "placeholder length header");
        check(phbb.getInt(12) == 1 && phbb.getInt(16) == 1 && phbb.getInt(20) == 1,
                "placeholder FS/HS/SS descriptor counts=1");
        check((ph[28] & 0xFF) == 0 && (ph[29] & 0xFF) == 0x06 && (ph[30] & 0xFF) == 0x01 && (ph[31] & 0xFF) == 0x01,
                "placeholder 0-ep PTP interface");

        byte[] phStr = UsbFunctionFsDescriptors.strings(UsbFunctionFsDescriptors.MODE_PLACEHOLDER);
        ByteBuffer phsbb = ByteBuffer.wrap(phStr).order(ByteOrder.LITTLE_ENDIAN);
        check(phsbb.getInt(0) == 2 && phsbb.getInt(8) == 1, "placeholder strings magic and count=1");
    }

    private static void testUsbMuxProtocol() {
        byte[] ver = UsbMuxProtocol.encodeVersion(2, 0);
        check(ver.length == 20, "version packet len");
        UsbMuxProtocol.Packet vp = UsbMuxProtocol.decode(ver, 0, ver.length, 0);
        check(vp != null && vp.protocol == UsbMuxProtocol.PROTO_VERSION, "version decode");
        int[] parsedVer = UsbMuxProtocol.parseVersionBody(vp.body);
        check(parsedVer != null && parsedVer[0] == 2 && parsedVer[1] == 0, "version major/minor");

        byte[] setup = UsbMuxProtocol.encodeSetup(new byte[]{0x07}, 0, 0xFFFF);
        UsbMuxProtocol.Packet sp = UsbMuxProtocol.decode(setup, 0, setup.length, 2);
        check(sp != null && sp.protocol == UsbMuxProtocol.PROTO_SETUP && sp.version == 2, "setup decode");
        check(sp.body.length == 1 && sp.body[0] == 0x07, "setup payload");

        byte[] payload = "hello-lockdownd".getBytes();
        byte[] tcp = UsbMuxProtocol.encodeTcp(
                2, 5, 3, 51234, 62078, 100L, 200L,
                UsbMuxProtocol.TCP_ACK | UsbMuxProtocol.TCP_PSH, 65535,
                payload, 0, payload.length);
        UsbMuxProtocol.Packet tp = UsbMuxProtocol.decode(tcp, 0, tcp.length, 2);
        check(tp != null && tp.protocol == UsbMuxProtocol.PROTO_TCP && tp.txSeq == 5 && tp.rxSeq == 3, "tcp hdr");
        UsbMuxProtocol.TcpSegment seg = UsbMuxProtocol.parseTcp(tp.body);
        check(seg != null && seg.srcPort == 51234 && seg.dstPort == 62078, "tcp ports");
        check(seg.seq == 100L && seg.ack == 200L, "tcp seq/ack");
        check(Arrays.equals(seg.payload, payload), "tcp payload roundtrip");
    }
}
