// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;

/**
 * Linux FunctionFS v2 descriptors and strings for the two root-gated USB bridge modes:
 * <ul>
 *   <li>{@link #MODE_USBMUX}: Apple USB Multiplexor Bulk interface
 *       ({@code 0xFF / 0xFE / 0x02}) for PC {@code usbmuxd} / {@code ideviceinfo} / i4Tools.</li>
 *   <li>{@link #MODE_CARPLAY_IAP2}: Apple iAP2 Bulk interface
 *       ({@code 0xFF / 0xF0 / 0x00}) aligned with CarVeX wired CarPlay role-switch skeleton.</li>
 * </ul>
 */
public final class UsbFunctionFsDescriptors {
    public static final String MODE_USBMUX = "usbmux";
    public static final String MODE_CARPLAY_IAP2 = "carplay_iap2";

    private static final int FUNCTIONFS_DESCRIPTORS_MAGIC_V2 = 3;
    private static final int FUNCTIONFS_STRINGS_MAGIC = 2;
    private static final int FUNCTIONFS_HAS_FS_DESC = 1;
    private static final int FUNCTIONFS_HAS_HS_DESC = 2;
    private static final int FUNCTIONFS_HAS_SS_DESC = 4;
    private static final int FUNCTIONFS_ALL_CTRL_RECIP = 64;
    private static final int FUNCTIONFS_CONFIG0_SETUP = 128;

    private UsbFunctionFsDescriptors() {}

    public static byte[] descriptors(String mode) {
        int subClass;
        int protocol;
        if (MODE_CARPLAY_IAP2.equals(mode)) {
            subClass = 0xF0;
            protocol = 0x00;
        } else {
            subClass = 0xFE;
            protocol = 0x02;
        }

        // Interface 0, 2 Bulk endpoints: IN (0x81), OUT (0x02).
        byte[] fsIface = new byte[]{9, 4, 0, 0, 2, (byte) 0xFF, (byte) subClass, (byte) protocol, 1};
        byte[] fsEpIn  = new byte[]{7, 5, (byte) 0x81, 2, 64, 0, 0};
        byte[] fsEpOut = new byte[]{7, 5, 0x02, 2, 64, 0, 0};

        byte[] hsIface = new byte[]{9, 4, 0, 0, 2, (byte) 0xFF, (byte) subClass, (byte) protocol, 1};
        byte[] hsEpIn  = new byte[]{7, 5, (byte) 0x81, 2, 0x00, 0x02, 0}; // 512 B
        byte[] hsEpOut = new byte[]{7, 5, 0x02, 2, 0x00, 0x02, 0};        // 512 B

        byte[] ssIface   = new byte[]{9, 4, 0, 0, 2, (byte) 0xFF, (byte) subClass, (byte) protocol, 1};
        byte[] ssEpIn    = new byte[]{7, 5, (byte) 0x81, 2, 0x00, 0x04, 0}; // 1024 B
        byte[] ssCompIn  = new byte[]{6, 0x30, 0, 0, 0, 0};
        byte[] ssEpOut   = new byte[]{7, 5, 0x02, 2, 0x00, 0x04, 0};        // 1024 B
        byte[] ssCompOut = new byte[]{6, 0x30, 0, 0, 0, 0};

        int bodyLen = (fsIface.length + fsEpIn.length + fsEpOut.length)
                + (hsIface.length + hsEpIn.length + hsEpOut.length)
                + (ssIface.length + ssEpIn.length + ssCompIn.length + ssEpOut.length + ssCompOut.length);

        int flags = FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC | FUNCTIONFS_HAS_SS_DESC
                | FUNCTIONFS_ALL_CTRL_RECIP | FUNCTIONFS_CONFIG0_SETUP;

        ByteBuffer buf = ByteBuffer.allocate(24 + bodyLen).order(ByteOrder.LITTLE_ENDIAN);
        buf.putInt(FUNCTIONFS_DESCRIPTORS_MAGIC_V2);
        buf.putInt(24 + bodyLen);
        buf.putInt(flags);
        buf.putInt(3); // FS count: iface + 2 endpoints
        buf.putInt(3); // HS count: iface + 2 endpoints
        buf.putInt(5); // SS count: iface + 2 * (endpoint + companion)
        buf.put(fsIface).put(fsEpIn).put(fsEpOut);
        buf.put(hsIface).put(hsEpIn).put(hsEpOut);
        buf.put(ssIface).put(ssEpIn).put(ssCompIn).put(ssEpOut).put(ssCompOut);
        return buf.array();
    }

    public static byte[] strings(String mode) {
        String text = MODE_CARPLAY_IAP2.equals(mode) ? "iAP Interface" : "Apple USB Multiplexor";
        byte[] label = text.getBytes(StandardCharsets.UTF_8);
        ByteBuffer data = ByteBuffer.allocate(16 + 2 + label.length + 1).order(ByteOrder.LITTLE_ENDIAN);
        data.putInt(FUNCTIONFS_STRINGS_MAGIC);
        data.putInt(data.capacity());
        data.putInt(1); // str_count
        data.putInt(1); // lang_count
        data.putShort((short) 0x0409); // en-US
        data.put(label);
        data.put((byte) 0);
        return data.array();
    }
}
