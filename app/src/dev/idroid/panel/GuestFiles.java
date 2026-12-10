// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Arrays;
import java.util.Enumeration;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * This project's own files for iOS's side that the package carries as assets and puts into
 * the root at every boot, so that they are always of the package's build: the speaker's
 * driver (guest/audio, scripts/build-audio.sh), which scripts/install-audio.sh puts there
 * from a computer, the installer and DNS daemons with their launchd jobs, and the managed
 * preference for an 8-bit framebuffer, in a Data volume made without it.
 */
final class GuestFiles {
    private static final String TAG = "iDroid";

    private GuestFiles() { }

    static void install(Context c, File root) {
        copy(c, "assets/audio/iDroidAudio.driver/", new File(root, "Library/Audio/Plug-Ins/HAL/iDroidAudio.driver"));
        if (copy(c, "assets/daemons/", new File(root, "usr/libexec")) > 0) daemonJobs(c, root);
        shallowFramebuffer(root);
        syncTimezone(root);
    }

    /** Aligns iOS /var/db/timezone/localtime with Android's current IANA timezone. */
    private static void syncTimezone(File root) {
        try {
            String tz = java.util.TimeZone.getDefault().getID();
            if (tz == null || tz.isEmpty() || tz.contains("..")) return;
            File zoneFile = new File(root, "usr/share/zoneinfo.default/" + tz);
            if (!zoneFile.isFile()) return;
            String want = "/var/db/timezone/zoneinfo/" + tz;
            File localtime = new File(root, "var/db/timezone/localtime");
            File parent = localtime.getParentFile();
            if (parent != null && !parent.isDirectory()) parent.mkdirs();
            try {
                if (want.equals(android.system.Os.readlink(localtime.getPath()))) return;
            } catch (android.system.ErrnoException ignored) {
            }
            localtime.delete();
            android.system.Os.symlink(want, localtime.getPath());
            Log.i(TAG, "synced guest timezone to " + tz);
        } catch (Exception e) {
            Log.w(TAG, "cannot sync guest timezone", e);
        }
    }

    /**
     * Core Animation composites into an 8-bit framebuffer: a managed preference of the user,
     * CAEnableDeepFramebuffer false, which `fwprep data` writes into a Data volume it makes, and
     * this into one made before. Without it the firmware's display (extended colour) gets a
     * deep framebuffer, RGB10A8_2P_XR10 with its alpha in a plane of its own, whose pipelines
     * read that plane in place, which a GPU without VK_EXT_attachment_feedback_loop_layout
     * cannot (backboardd aborts), and whose 10-bit words the display shows as 8-bit ones.
     * A file there with the key is left as it is.
     */
    private static void shallowFramebuffer(File root) {
        File f = new File(root, "private/var/Managed Preferences/mobile/.GlobalPreferences.plist");
        String key = "CAEnableDeepFramebuffer";
        try {
            if (f.exists() && new String(readAll(f), java.nio.charset.StandardCharsets.ISO_8859_1).contains(key)) return;
            if (!f.getParentFile().isDirectory() && !f.getParentFile().mkdirs()) throw new IOException("no " + f.getParent());
            String plist = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    + "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                    + "<plist version=\"1.0\">\n<dict>\n\t<key>" + key + "</key>\n\t<false/>\n</dict>\n</plist>\n";
            File fresh = new File(f.getPath() + ".new");
            try (OutputStream out = new FileOutputStream(fresh)) {
                out.write(plist.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            }
            fresh.setReadable(true, false);
            if (!fresh.renameTo(f)) throw new IOException("cannot put " + f + " in place");
        } catch (IOException e) {
            Log.w(TAG, "cannot set the framebuffer's depth", e);
        }
    }

    // fwprep owns the base job cache, and applyCarPlayAndBluetoothOverlay upgrades Bluetooth + CarPlay jobs in place.
    private static void daemonJobs(Context c, File root) {
        File cache = new File(root, "System/Library/xpc/launchd.plist");
        if (!cache.exists()) return;
        try {
            byte[] all = readAll(cache);
            String jobs = new String(all, java.nio.charset.StandardCharsets.ISO_8859_1);
            File stamp = new File(root, "System/Library/xpc/.launchd.pruned");
            String stampStr = stamp.exists() ? new String(readAll(stamp), java.nio.charset.StandardCharsets.ISO_8859_1) : "";
            boolean pruneCurrent = "p1-2-v7\n".equals(stampStr) || "p1-2-v8\n".equals(stampStr);
            if (!pruneCurrent || !jobs.contains("dev.idroid.installd") ||
                    jobs.contains("dev.idroid.dns") != new File(root, "usr/libexec/idroid-dns").exists()) {
                File fwprep = new File(c.getApplicationInfo().nativeLibraryDir, "libfwprep.so");
                if (fwprep.exists()) {
                    Process p = new ProcessBuilder(fwprep.getPath(), "job", "-root", root.getPath())
                            .redirectErrorStream(true)
                            .redirectOutput(new File(root.getParentFile(), "fwprep-job.log"))
                            .start();
                    if (!p.waitFor(30, java.util.concurrent.TimeUnit.SECONDS)) p.destroy();
                    else if (p.exitValue() != 0) Log.w(TAG, "fwprep job failed (files/fwprep-job.log)");
                }
            }
            applyCarPlayAndBluetoothOverlay(root);
        } catch (IOException e) {
            Log.w(TAG, "cannot register guest daemons", e);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    private static final String CARPLAY_BT_STAMP = "carplay-bt-v2\n";
    private static final String[] REENABLED_CARPLAY_KEYS = {
            "/System/Library/LaunchDaemons/com.apple.accessoryd.plist",
            "/System/Library/LaunchDaemons/com.apple.caraccessoryd.plist",
            "/System/Library/LaunchDaemons/com.apple.carkitd.plist",
    };
    private static final String[] REENABLED_CARPLAY_LABELS = {
            "com.apple.accessoryd",
            "com.apple.caraccessoryd",
            "com.apple.carkitd",
    };
    private static final String[] DEFAULT_BT_MACH_SERVICES = {
            "com.apple.server.bluetooth.general.xpc",
            "com.apple.server.bluetooth.le.att.xpc",
            "com.apple.server.bluetooth.le.pipe.xpc",
            "com.apple.server.bluetooth.classic.xpc",
            "com.apple.server.bluetooth.bbprovider.xpc",
            "com.apple.server.bluetooth",
            "com.apple.bluetooth.xpc",
            "com.apple.bluetooth.cloudkit.xpc",
            "com.apple.bluetooth.BTPacketLogger",
            "com.apple.bluetooth.BTPacketLogger.ios",
            "com.apple.BTAudioHALPlugin.xpc",
            "com.apple.ExposureNotification",
            "com.apple.ULLAConcierge.xpc.diagnostics",
            "com.apple.usernotifications.delegate.com.apple.ExposureNotification.UserNotification",
            "com.apple.wirelessproxd",
            "dev.idroid.bt.service",
    };

    @SuppressWarnings("unchecked")
    private static void applyCarPlayAndBluetoothOverlay(File root) throws IOException {
        File btBin = new File(root, "usr/libexec/idroid-bt");
        if (!btBin.exists()) return;
        File cache = new File(root, "System/Library/xpc/launchd.plist");
        File overlayStamp = new File(root, "System/Library/xpc/.launchd.carplay");
        if (overlayStamp.exists() && CARPLAY_BT_STAMP.equals(
                new String(readAll(overlayStamp), java.nio.charset.StandardCharsets.ISO_8859_1))) {
            return;
        }
        Object parsed = BPlist.parse(readAll(cache));
        if (!(parsed instanceof java.util.Map)) return;
        java.util.Map<String, Object> doc = (java.util.Map<String, Object>) parsed;
        Object ldsRaw = doc.get("LaunchDaemons");
        if (!(ldsRaw instanceof java.util.Map)) return;
        java.util.Map<String, Object> lds = (java.util.Map<String, Object>) ldsRaw;

        java.util.Map<String, Object> origLds = null;
        File origFile = new File(root, "System/Library/xpc/launchd.plist.orig");
        if (origFile.exists()) {
            try {
                Object op = BPlist.parse(readAll(origFile));
                if (op instanceof java.util.Map) {
                    Object ol = ((java.util.Map<String, Object>) op).get("LaunchDaemons");
                    if (ol instanceof java.util.Map) origLds = (java.util.Map<String, Object>) ol;
                }
            } catch (IOException ignored) {
            }
        }

        if (origLds != null) {
            for (String key : REENABLED_CARPLAY_KEYS) {
                Object rawJob = origLds.get(key);
                if (rawJob instanceof java.util.Map) {
                    java.util.Map<String, Object> job = new java.util.LinkedHashMap<>((java.util.Map<String, Object>) rawJob);
                    job.remove("RunAtLoad");
                    job.remove("KeepAlive");
                    job.remove("LaunchEvents");
                    lds.put(key, job);
                }
            }
        }

        java.util.Map<String, Object> btServices = new java.util.LinkedHashMap<>();
        for (String svc : DEFAULT_BT_MACH_SERVICES) {
            btServices.put(svc, Boolean.TRUE);
        }
        String btdKey = "/System/Library/LaunchDaemons/com.apple.bluetoothd.plist";
        Object btdSource = origLds != null && origLds.get(btdKey) != null ? origLds.get(btdKey) : lds.get(btdKey);
        if (btdSource instanceof java.util.Map) {
            Object ms = ((java.util.Map<String, Object>) btdSource).get("MachServices");
            if (ms instanceof java.util.Map) {
                btServices.putAll((java.util.Map<String, Object>) ms);
            }
        }
        btServices.put("dev.idroid.bt.service", Boolean.TRUE);
        lds.remove(btdKey);

        java.util.Map<String, Object> btJob = new java.util.LinkedHashMap<>();
        btJob.put("Label", "dev.idroid.bt");
        btJob.put("ProgramArguments", new java.util.ArrayList<Object>(Arrays.asList("/usr/libexec/idroid-bt")));
        btJob.put("UserName", "mobile");
        btJob.put("RunAtLoad", Boolean.TRUE);
        btJob.put("KeepAlive", Boolean.TRUE);
        btJob.put("MachServices", btServices);
        lds.put("/System/Library/LaunchDaemons/dev.idroid.bt.plist", btJob);

        byte[] outBytes = BPlist.write(doc);
        File tmpCache = new File(cache.getPath() + ".tmp");
        try (OutputStream out = new FileOutputStream(tmpCache)) {
            out.write(outBytes);
        }
        if (!tmpCache.renameTo(cache)) throw new IOException("cannot replace launchd.plist");

        patchDisabledPlist(new File(root, "private/var/db/com.apple.xpc.launchd/disabled.plist"));

        try (OutputStream out = new FileOutputStream(overlayStamp)) {
            out.write(CARPLAY_BT_STAMP.getBytes(java.nio.charset.StandardCharsets.ISO_8859_1));
        }
        Log.i(TAG, "updated launchd.plist for idroid-bt + CarPlay daemons");
    }

    @SuppressWarnings("unchecked")
    private static void patchDisabledPlist(File disabledFile) {
        if (!disabledFile.exists()) return;
        try {
            byte[] raw = readAll(disabledFile);
            if (BPlist.isBinaryPlist(raw)) {
                Object parsed = BPlist.parse(raw);
                if (parsed instanceof java.util.Map) {
                    java.util.Map<String, Object> map = (java.util.Map<String, Object>) parsed;
                    for (String lbl : REENABLED_CARPLAY_LABELS) map.remove(lbl);
                    map.put("com.apple.bluetoothd", Boolean.TRUE);
                    byte[] out = BPlist.write(map);
                    File tmp = new File(disabledFile.getPath() + ".tmp");
                    try (OutputStream os = new FileOutputStream(tmp)) { os.write(out); }
                    tmp.renameTo(disabledFile);
                }
                return;
            }
            String xml = new String(raw, java.nio.charset.StandardCharsets.UTF_8);
            for (String lbl : REENABLED_CARPLAY_LABELS) {
                xml = xml.replace("\t<key>" + lbl + "</key>\n\t<true/>\n", "");
                xml = xml.replace("<key>" + lbl + "</key><true/>", "");
            }
            if (!xml.contains("<key>com.apple.bluetoothd</key>")) {
                int end = xml.lastIndexOf("</dict>");
                if (end > 0) {
                    xml = xml.substring(0, end)
                            + "\t<key>com.apple.bluetoothd</key>\n\t<true/>\n"
                            + xml.substring(end);
                }
            }
            File tmp = new File(disabledFile.getPath() + ".tmp");
            try (OutputStream os = new FileOutputStream(tmp)) {
                os.write(xml.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            }
            tmp.setReadable(true, false);
            tmp.renameTo(disabledFile);
        } catch (IOException e) {
            Log.w(TAG, "cannot patch disabled.plist", e);
        }
    }

    /**
     * The package's files under `prefix` into `to`, where they differ; none: nothing.
     * Returns how many files the package has there (0 also when it cannot be read).
     */
    private static int copy(Context c, String prefix, File to) {
        int files = 0;
        try (ZipFile apk = new ZipFile(c.getApplicationInfo().sourceDir)) {
            for (Enumeration<? extends ZipEntry> all = apk.entries(); all.hasMoreElements(); ) {
                ZipEntry e = all.nextElement();
                if (e.isDirectory() || !e.getName().startsWith(prefix)) continue;
                files++;
                File f = new File(to, e.getName().substring(prefix.length()));
                if (!f.getCanonicalPath().startsWith(to.getCanonicalPath() + File.separator)) continue;
                f.getParentFile().mkdirs();
                byte[] bytes;
                try (InputStream in = apk.getInputStream(e)) {
                    bytes = readAll(in);
                }
                if (f.exists() && f.length() == bytes.length && Arrays.equals(bytes, readAll(f))) continue;
                // A new file, not the old one written over: a process that has it mapped keeps its own.
                File fresh = new File(f.getPath() + ".new");
                try (OutputStream out = new FileOutputStream(fresh)) {
                    out.write(bytes);
                }
                if (!fresh.renameTo(f)) throw new IOException("cannot put " + f + " in place");
                f.setExecutable(true, false);
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot install " + prefix, e);
            return 0;
        }
        return files;
    }

    private static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream all = new ByteArrayOutputStream();
        byte[] buf = new byte[65536];
        for (int n; (n = in.read(buf)) > 0; ) all.write(buf, 0, n);
        return all.toByteArray();
    }

    private static byte[] readAll(File f) throws IOException {
        try (InputStream in = new FileInputStream(f)) {
            return readAll(in);
        }
    }
}
