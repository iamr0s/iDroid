// SPDX-License-Identifier: GPL-3.0-or-later

import dev.idroid.panel.UsbEp0RolePolicy;
import dev.idroid.panel.UsbFunctionFsDescriptors;
import dev.idroid.panel.UsbMuxProtocol;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;

/** Host JVM unit test verifying FunctionFS descriptors, EP0 role-switch policy, and usbmux framing. */
public final class UsbBridgeHostTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("FAIL: " + msg);
    }

    public static void main(String[] args) {
        testDescriptors();
        testEp0RolePolicy();
        testUsbMuxProtocol();
        System.out.println("PASS: UsbBridgeHostTest (descriptors + ep0 role policy + usbmux v2)");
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

        byte[] cp = UsbFunctionFsDescriptors.descriptors(UsbFunctionFsDescriptors.MODE_CARPLAY_IAP2);
        check((cp[29] & 0xFF) == 0xFF && (cp[30] & 0xFF) == 0xF0 && (cp[31] & 0xFF) == 0x00,
                "carplay iAP2 interface class/subclass/protocol");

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

    private static void testEp0RolePolicy() {
        UsbEp0RolePolicy p = new UsbEp0RolePolicy(1L, 16);

        // 0xC0 / 0x53 -> 01 00 00 00
        byte[] q53 = new byte[]{(byte) 0xC0, 0x53, 0, 0, 0, 0, 4, 0};
        UsbEp0RolePolicy.Decision d53 = p.prepare(q53, 1L,
                new UsbEp0RolePolicy.Context(1L, UsbEp0RolePolicy.Role.DEVICE, UsbEp0RolePolicy.Phase.IN_DATA, true, 64));
        check(d53 instanceof UsbEp0RolePolicy.Decision.Reply, "0x53 reply");
        check(Arrays.equals(((UsbEp0RolePolicy.Decision.Reply) d53).responseBytes(), new byte[]{1, 0, 0, 0}),
                "0x53 bytes");
        check(p.completeStatus(1L, 1L, UsbEp0RolePolicy.Phase.STATUS, true)
                == UsbEp0RolePolicy.Completion.NoRoleRequest.INSTANCE, "0x53 no role request");

        // 0xC0 / 0x45 -> 03 03 03
        byte[] q45 = new byte[]{(byte) 0xC0, 0x45, 0, 0, 0, 0, 3, 0};
        UsbEp0RolePolicy.Decision d45 = p.prepare(q45, 2L,
                new UsbEp0RolePolicy.Context(1L, UsbEp0RolePolicy.Role.DEVICE, UsbEp0RolePolicy.Phase.IN_DATA, true, 64));
        check(d45 instanceof UsbEp0RolePolicy.Decision.Reply, "0x45 reply");
        check(Arrays.equals(((UsbEp0RolePolicy.Decision.Reply) d45).responseBytes(), new byte[]{3, 3, 3}),
                "0x45 bytes");
        check(p.completeStatus(2L, 1L, UsbEp0RolePolicy.Phase.STATUS, true)
                == UsbEp0RolePolicy.Completion.NoRoleRequest.INSTANCE, "0x45 no role request");

        // 0x40 / 0x51 wValue=1 -> RoleRequestQueued(gen=1, selector=1)
        byte[] q51 = new byte[]{0x40, 0x51, 1, 0, 0, 0, 0, 0};
        UsbEp0RolePolicy.Decision d51 = p.prepare(q51, 3L,
                new UsbEp0RolePolicy.Context(1L, UsbEp0RolePolicy.Role.DEVICE, UsbEp0RolePolicy.Phase.OUT_NO_DATA, true, 64));
        check(d51 instanceof UsbEp0RolePolicy.Decision.Reply, "0x51 reply");
        UsbEp0RolePolicy.Completion c51 = p.completeStatus(3L, 1L, UsbEp0RolePolicy.Phase.STATUS, true);
        check(c51 instanceof UsbEp0RolePolicy.Completion.RoleRequestQueued, "0x51 queues role switch");
        check(((UsbEp0RolePolicy.Completion.RoleRequestQueued) c51).selector == 1, "0x51 selector=1");

        // Duplicate 0x51 in same generation is suppressed
        UsbEp0RolePolicy.Decision d51Dup = p.prepare(q51, 4L,
                new UsbEp0RolePolicy.Context(1L, UsbEp0RolePolicy.Role.DEVICE, UsbEp0RolePolicy.Phase.OUT_NO_DATA, true, 64));
        check(d51Dup instanceof UsbEp0RolePolicy.Decision.Reply, "0x51 dup ack");
        check(p.completeStatus(4L, 1L, UsbEp0RolePolicy.Phase.STATUS, true)
                == UsbEp0RolePolicy.Completion.NoRoleRequest.INSTANCE, "0x51 dup suppressed");

        // Stale generation rejected
        p.advanceGeneration(2L);
        UsbEp0RolePolicy.Decision stale = p.prepare(q53, 10L,
                new UsbEp0RolePolicy.Context(1L, UsbEp0RolePolicy.Role.DEVICE, UsbEp0RolePolicy.Phase.IN_DATA, true, 64));
        check(stale instanceof UsbEp0RolePolicy.Decision.Stall, "stale gen stalled");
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
