// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.ClipData;
import android.content.Context;
import android.content.Intent;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/**
 * Structured CarPlay protocol & native-call tracer for studying Wireless CarPlay
 * (Bluetooth iAP2/RFCOMM/GATT, Wi-Fi SoftAP/802.11/RTSP/AirPlay/mDNS, VideoToolbox H.264,
 * and IOKit/IOHIDUserDevice calls).
 *
 * Controlled by {@code files/carplay-trace.enabled} so both Java host bridges and C++
 * {@code ikernel} toggle cleanly without polling or restarts.
 */
final class CarPlayTrace {
    private static final String TAG = "iDroid";
    static final String FLAG_FILE = "carplay-trace.enabled";
    static final String DISABLED_FLAG_FILE = "carplay-trace.disabled";
    static final String HOST_LOG = "carplay-trace-host.jsonl";
    static final String KERNEL_LOG = "carplay-trace-kernel.jsonl";
    private static final long MAX_FILE_BYTES = 64L << 20;
    private static final int MAX_HEX_BYTES = 512;

    private static final Object LOCK = new Object();
    private static volatile boolean enabled;
    private static volatile File homeDir;
    private static FileOutputStream hostOut;

    static final int STAGE_IDLE = 0;
    static final int STAGE_BT_RFCOMM = 1;
    static final int STAGE_IAP2_SYNC = 2;
    static final int STAGE_IAP2_IDENT = 3;
    static final int STAGE_IAP2_WIFI_CRED = 4;
    static final int STAGE_WIFI_ASSOC = 5;
    static final int STAGE_MDNS_DISCOVER = 6;
    static final int STAGE_AIRPLAY_PAIR = 7;
    static final int STAGE_RTSP_SETUP = 8;
    static final int STAGE_STREAMING = 9;
    static final int STAGE_TEARDOWN = 10;

    private static volatile int fsmStage = STAGE_IDLE;
    private static long fsmStageTsMs = 0L;

    static String stageName(int s) {
        switch (s) {
            case STAGE_IDLE: return "S0_IDLE";
            case STAGE_BT_RFCOMM: return "S1_BT_RFCOMM";
            case STAGE_IAP2_SYNC: return "S2_IAP2_SYNC";
            case STAGE_IAP2_IDENT: return "S3_IAP2_IDENT";
            case STAGE_IAP2_WIFI_CRED: return "S4_IAP2_WIFI_CRED";
            case STAGE_WIFI_ASSOC: return "S5_WIFI_ASSOC";
            case STAGE_MDNS_DISCOVER: return "S6_MDNS_DISCOVER";
            case STAGE_AIRPLAY_PAIR: return "S7_AIRPLAY_PAIR";
            case STAGE_RTSP_SETUP: return "S8_RTSP_SETUP";
            case STAGE_STREAMING: return "S9_STREAMING";
            case STAGE_TEARDOWN: return "S10_TEARDOWN";
            default: return "S0_IDLE";
        }
    }

    private static void advanceStageLocked(int newStage, String trigger) {
        int prev = fsmStage;
        if (prev == newStage) return;
        if (newStage != STAGE_TEARDOWN && newStage != STAGE_IDLE && prev != STAGE_TEARDOWN && newStage < prev) {
            return;
        }
        long now = System.currentTimeMillis();
        long delta = (fsmStageTsMs > 0L && now >= fsmStageTsMs) ? (now - fsmStageTsMs) : 0L;
        fsmStage = newStage;
        fsmStageTsMs = now;
        writeLineLocked("FSM", "SYS", "TRANSITION",
                stageName(prev) + " -> " + stageName(newStage) + " (+" + delta + "ms) trigger=" + trigger);
    }

    private static void inferFsmLocked(String layer, String event, String detail, String iap2) {
        if ("BT_SDP".equals(layer) && event != null && event.contains("ACCEPT")) {
            advanceStageLocked(STAGE_BT_RFCOMM, "BT_SDP:" + event);
        } else if ("BT_IAP2".equals(layer)) {
            if ("RFCOMM_CLOSED".equals(event)) {
                advanceStageLocked(STAGE_TEARDOWN, "BT_IAP2:RFCOMM_CLOSED");
            } else if ("RFCOMM_BOUND".equals(event)) {
                advanceStageLocked(STAGE_BT_RFCOMM, "BT_IAP2:RFCOMM_BOUND");
            } else if (iap2 != null && !iap2.isEmpty()) {
                if (iap2.contains("WiFiInformation")) {
                    advanceStageLocked(STAGE_IAP2_WIFI_CRED, "BT_IAP2:WiFiInformation");
                } else if (iap2.contains("Identification") || iap2.contains("Auth")) {
                    advanceStageLocked(STAGE_IAP2_IDENT, "BT_IAP2:IdentOrAuth");
                } else if (iap2.contains("iAP2_DETECT_SYNC") || iap2.contains("SYN")) {
                    advanceStageLocked(STAGE_IAP2_SYNC, "BT_IAP2:LinkSync");
                }
            }
        } else if ("WIFI_CTRL".equals(layer) && event != null &&
                (event.contains("CONNECT") || event.contains("ASSOCIATE"))) {
            advanceStageLocked(STAGE_WIFI_ASSOC, "WIFI_CTRL:" + event);
        } else if ("VENC_H264".equals(layer) && event != null &&
                (event.contains("FIRST_FRAME") || event.contains("IDR"))) {
            advanceStageLocked(STAGE_STREAMING, "VENC_H264:" + event);
        }
    }

    private CarPlayTrace() {}

    static void init(Context c) {
        if (c == null) return;
        File h = Kernel.home(c.getApplicationContext());
        homeDir = h;
        synchronized (LOCK) {
            File flag = new File(h, FLAG_FILE);
            File disabledFlag = new File(h, DISABLED_FLAG_FILE);
            if (disabledFlag.isFile()) {
                if (flag.isFile()) flag.delete();
                enabled = false;
                return;
            }
            if (!flag.isFile()) {
                if (!h.isDirectory()) h.mkdirs();
                try {
                    flag.createNewFile();
                } catch (IOException e) {
                    Log.w(TAG, "CarPlayTrace: failed to create default flag", e);
                }
            }
            enabled = flag.isFile();
        }
    }

    static boolean isEnabled() {
        return enabled;
    }

    static boolean setEnabled(Context c, boolean on) {
        if (c != null) homeDir = Kernel.home(c.getApplicationContext());
        File h = homeDir;
        if (h == null) return false;
        synchronized (LOCK) {
            File flag = new File(h, FLAG_FILE);
            File disabledFlag = new File(h, DISABLED_FLAG_FILE);
            if (on) {
                if (!h.isDirectory()) h.mkdirs();
                if (disabledFlag.isFile()) disabledFlag.delete();
                try {
                    if (!flag.isFile()) flag.createNewFile();
                } catch (IOException e) {
                    Log.w(TAG, "CarPlayTrace: failed to create flag", e);
                }
                enabled = flag.isFile();
                if (enabled) {
                    writeLineLocked("SYS", "INFO", "TRACE_ENABLED", "CarPlay protocol & native call trace enabled");
                }
            } else {
                if (enabled) {
                    writeLineLocked("SYS", "INFO", "TRACE_DISABLED", "CarPlay protocol & native call trace disabled");
                }
                enabled = false;
                if (flag.isFile()) flag.delete();
                if (!h.isDirectory()) h.mkdirs();
                try {
                    if (!disabledFlag.isFile()) disabledFlag.createNewFile();
                } catch (IOException e) {
                    Log.w(TAG, "CarPlayTrace: failed to create disabled flag", e);
                }
                closeOutLocked();
            }
            return enabled;
        }
    }

    static void clear(Context c) {
        if (c != null) homeDir = Kernel.home(c.getApplicationContext());
        File h = homeDir;
        if (h == null) return;
        synchronized (LOCK) {
            closeOutLocked();
            new File(h, HOST_LOG).delete();
            new File(h, HOST_LOG + ".prev").delete();
            new File(h, KERNEL_LOG).delete();
            new File(h, KERNEL_LOG + ".prev").delete();
        }
    }

    static String statusSummary(Context c) {
        if (c != null && homeDir == null) init(c);
        File h = homeDir;
        long total = 0L;
        if (h != null) {
            File f1 = new File(h, HOST_LOG);
            File f2 = new File(h, KERNEL_LOG);
            if (f1.isFile()) total += f1.length();
            if (f2.isFile()) total += f2.length();
        }
        String sizeStr = formatBytes(total);
        if (enabled) {
            return "ON · Recording BT/Wi-Fi/RTSP/IOKit/VT (" + sizeStr + ")";
        }
        return total > 0 ? "OFF · Tap to enable (" + sizeStr + " saved)" : "OFF · Tap to record BT/Wi-Fi/Native CarPlay calls";
    }

    static void log(String layer, String dir, String event, String detail) {
        if (!enabled) return;
        synchronized (LOCK) {
            if (!enabled) return;
            inferFsmLocked(layer, event, detail, "");
            writeLineLocked(layer, dir, event, detail);
        }
    }

    static void logBytes(String layer, String dir, String event, String peer, byte[] data, int len, String extra) {
        if (!enabled || data == null || len <= 0) return;
        int cap = Math.min(len, MAX_HEX_BYTES);
        String hex = toHex(data, cap);
        String iap2 = "BT_IAP2".equals(layer) ? decodeIap2(data, len) : "";
        StringBuilder sb = new StringBuilder(128 + cap * 2);
        if (peer != null && !peer.isEmpty()) sb.append("peer=").append(peer).append(' ');
        sb.append("len=").append(len);
        if (extra != null && !extra.isEmpty()) sb.append(' ').append(extra);
        if (!iap2.isEmpty()) sb.append(" iap2=[").append(iap2).append(']');
        sb.append(" hex=").append(hex);
        if (len > cap) sb.append("...(trunc)");
        synchronized (LOCK) {
            if (!enabled) return;
            inferFsmLocked(layer, event, sb.toString(), iap2);
            writeLineLocked(layer, dir, event, sb.toString());
        }
    }

    private static void writeLineLocked(String layer, String dir, String event, String detail) {
        File h = homeDir;
        if (h == null) return;
        try {
            File f = new File(h, HOST_LOG);
            if (hostOut != null && f.isFile() && f.length() > MAX_FILE_BYTES) {
                closeOutLocked();
                File prev = new File(h, HOST_LOG + ".prev");
                prev.delete();
                f.renameTo(prev);
            }
            if (hostOut == null) {
                if (!h.isDirectory()) h.mkdirs();
                hostOut = new FileOutputStream(f, true);
            }
            StringBuilder j = new StringBuilder(256);
            j.append("{\"ts_ms\":").append(System.currentTimeMillis())
             .append(",\"stage\":\"").append(stageName(fsmStage))
             .append("\",\"layer\":\"").append(esc(layer))
             .append("\",\"dir\":\"").append(esc(dir))
             .append("\",\"event\":\"").append(esc(event))
             .append("\",\"detail\":\"").append(esc(detail))
             .append("\"}\n");
            hostOut.write(j.toString().getBytes(StandardCharsets.UTF_8));
            hostOut.flush();
        } catch (IOException e) {
            closeOutLocked();
        }
    }

    private static void closeOutLocked() {
        if (hostOut != null) {
            try { hostOut.close(); } catch (IOException ignored) { }
            hostOut = null;
        }
    }

    /**
     * Lightweight iAP2 Link + Control Session header dissector for CarPlay RFCOMM frames.
     * Parses FF 5A link header and 40 40 control message IDs without altering the stream.
     */
    static String decodeIap2(byte[] d, int len) {
        if (d == null || len < 6) return "";
        int b0 = d[0] & 0xFF;
        int b1 = d[1] & 0xFF;
        if (b0 == 0xFF && b1 == 0x55 && len >= 6) {
            return "iAP2_DETECT_SYNC";
        }
        if (b0 != 0xFF || b1 != 0x5A || len < 9) return "";
        int pktLen = ((d[2] & 0xFF) << 8) | (d[3] & 0xFF);
        int ctrl = d[4] & 0xFF;
        int seq = d[5] & 0xFF;
        int ack = d[6] & 0xFF;
        int sess = d[7] & 0xFF;
        StringBuilder sb = new StringBuilder(96);
        sb.append("pktLen=").append(pktLen)
          .append(" ctrl=").append(ctrlFlags(ctrl))
          .append(" seq=").append(seq)
          .append(" ack=").append(ack)
          .append(" sess=").append(sess);
        // Control session payload starts at offset 9 with 0x40 0x40 <msgLen:2> <msgId:2>
        if (len >= 15 && (d[9] & 0xFF) == 0x40 && (d[10] & 0xFF) == 0x40) {
            int msgLen = ((d[11] & 0xFF) << 8) | (d[12] & 0xFF);
            int msgId = ((d[13] & 0xFF) << 8) | (d[14] & 0xFF);
            sb.append(String.format(Locale.US, " msg=0x%04X(%s) msgLen=%d", msgId, iap2MsgName(msgId), msgLen));
        }
        return sb.toString();
    }

    private static String ctrlFlags(int c) {
        StringBuilder sb = new StringBuilder();
        if ((c & 0x80) != 0) sb.append("SYN|");
        if ((c & 0x40) != 0) sb.append("ACK|");
        if ((c & 0x20) != 0) sb.append("EAK|");
        if ((c & 0x10) != 0) sb.append("RST|");
        if ((c & 0x08) != 0) sb.append("SLP|");
        if (sb.length() == 0) return String.format(Locale.US, "0x%02X", c);
        sb.setLength(sb.length() - 1);
        return sb.toString();
    }

    private static String iap2MsgName(int id) {
        switch (id) {
            case 0xAA00: return "RequestAuthCertificate";
            case 0xAA01: return "AuthCertificate";
            case 0xAA02: return "RequestAuthChallengeResponse";
            case 0xAA03: return "AuthResponse";
            case 0xAA04: return "AuthFailed";
            case 0xAA05: return "AuthSucceeded";
            case 0xAA06: return "RequestAuthSerialNumber";
            case 0xAA07: return "AuthSerialNumber";
            case 0x1D00: return "StartIdentification";
            case 0x1D01: return "IdentificationInformation";
            case 0x1D02: return "IdentificationAccepted";
            case 0x1D03: return "IdentificationRejected";
            case 0x1D05: return "CancelIdentification";
            case 0x1D06: return "IdentificationInfoUpdate";
            case 0x4E01: return "RequestWiFiInformation/CarPlay";
            case 0x4E02: return "WiFiInformation";
            case 0x4E03: return "CarPlayAvailability/WiFi";
            case 0x4E04: return "StartWirelessCarPlay";
            case 0xEA00: return "StartExternalAccessorySession";
            case 0xEA01: return "StopExternalAccessorySession";
            case 0x6800: return "StartHID";
            case 0x6801: return "DeviceHIDReport";
            case 0x6802: return "AccessoryHIDReport";
            case 0x6803: return "StopHID";
            case 0xAE00: return "StartPowerUpdates";
            case 0xAE01: return "PowerUpdate";
            case 0xAE03: return "PowerSourceUpdate";
            case 0x4C00: return "DeviceInformationUpdate";
            case 0x4C01: return "DeviceLanguageUpdate";
            case 0x4C02: return "DeviceTimeUpdate";
            case 0x4C03: return "DeviceUUIDUpdate";
            case 0x5000: return "StartMediaLibraryInfo";
            case 0x5200: return "StartNowPlayingUpdates";
            case 0xFFFA: return "StartLocationInformation";
            case 0xFFFB: return "LocationInformation";
            default: return "Unknown";
        }
    }

    static File exportZip(Context c) throws IOException {
        File dir = LogProvider.dir(c);
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("no " + dir);
        String stamp = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new Date());
        File zip = new File(dir, "idroid-carplay-trace-" + stamp + ".zip");
        File home = Kernel.home(c);
        try (ZipOutputStream out = new ZipOutputStream(new FileOutputStream(zip))) {
            String meta = "CarPlay Protocol & Native Call Trace\nCollected: " + new Date() + "\n"
                    + "Enabled: " + enabled + "\n\n" + SettingsActivity.device(c) + "\n";
            out.putNextEntry(new ZipEntry("README.txt"));
            out.write(meta.getBytes(StandardCharsets.UTF_8));
            out.closeEntry();

            addTail(out, HOST_LOG, new File(home, HOST_LOG), 32L << 20);
            addTail(out, KERNEL_LOG, new File(home, KERNEL_LOG), 32L << 20);
            addTail(out, HOST_LOG + ".prev", new File(home, HOST_LOG + ".prev"), 16L << 20);
            addTail(out, KERNEL_LOG + ".prev", new File(home, KERNEL_LOG + ".prev"), 16L << 20);
        }
        return zip;
    }

    static void share(Activity a, File zip) {
        android.net.Uri uri = LogProvider.uri(zip);
        Intent send = new Intent(Intent.ACTION_SEND)
                .setType("application/zip")
                .putExtra(Intent.EXTRA_STREAM, uri)
                .putExtra(Intent.EXTRA_SUBJECT, zip.getName())
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        send.setClipData(ClipData.newRawUri(zip.getName(), uri));
        Intent chooser = Intent.createChooser(send, "Export CarPlay Trace");
        chooser.putExtra(Intent.EXTRA_EXCLUDE_COMPONENTS,
                new android.content.ComponentName[] {new android.content.ComponentName(a, InstallActivity.class)});
        a.startActivity(chooser);
    }

    private static void addTail(ZipOutputStream out, String name, File f, long max) throws IOException {
        if (!f.isFile() || f.length() == 0) return;
        try (RandomAccessFile r = new RandomAccessFile(f, "r")) {
            long len = r.length(), from = Math.max(0, len - max);
            out.putNextEntry(new ZipEntry(name));
            r.seek(from);
            if (from > 0) while (r.getFilePointer() < len && r.read() != '\n') { }
            byte[] buf = new byte[64 << 10];
            for (int n; (n = r.read(buf)) > 0; ) out.write(buf, 0, n);
            out.closeEntry();
        } catch (IOException e) {
            try { out.closeEntry(); } catch (IOException ignored) { }
        }
    }

    private static String toHex(byte[] b, int len) {
        char[] hex = "0123456789abcdef".toCharArray();
        char[] out = new char[len * 2];
        for (int i = 0; i < len; i++) {
            int v = b[i] & 0xFF;
            out[i * 2] = hex[v >>> 4];
            out[i * 2 + 1] = hex[v & 0x0F];
        }
        return new String(out);
    }

    private static String esc(String s) {
        if (s == null) return "";
        StringBuilder sb = new StringBuilder(s.length() + 16);
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '\\') sb.append("\\\\");
            else if (c == '"') sb.append("\\\"");
            else if (c == '\n') sb.append("\\n");
            else if (c == '\r') sb.append("\\r");
            else if (c == '\t') sb.append("\\t");
            else if (c < 0x20) sb.append(String.format(Locale.US, "\\u%04x", (int) c));
            else sb.append(c);
        }
        return sb.toString();
    }

    private static String formatBytes(long b) {
        if (b < 1024) return b + " B";
        if (b < (1024 * 1024)) return String.format(Locale.US, "%.1f KB", b / 1024.0);
        return String.format(Locale.US, "%.1f MB", b / (1024.0 * 1024.0));
    }
}
