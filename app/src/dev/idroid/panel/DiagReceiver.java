// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.Map;

/**
 * Rootless diagnostic snapshotter: preserves previous boot logs before Kernel.boot / Gpu.start
 * truncates them, and dumps internal guest logs/crashes/diagnostics to getExternalFilesDir("diag")
 * on ACTION_DUMP_DIAG without booting or disturbing the guest kernel.
 */
public final class DiagReceiver extends BroadcastReceiver {
    private static final String TAG = "iDroid";
    public static final String ACTION_DUMP_DIAG = "dev.idroid.panel.ACTION_DUMP_DIAG";
    public static final String ACTION_RUN_VT_SELFTEST = "dev.idroid.panel.ACTION_RUN_VT_SELFTEST";
    public static final String ACTION_SET_CARPLAY_TRACE = "dev.idroid.panel.ACTION_SET_CARPLAY_TRACE";
    private static final long MAX_TAIL_BYTES = 16L << 20;

    static void archivePreBootLogs(Context c) {
        try {
            File ext = c.getExternalFilesDir("diag");
            if (ext == null) return;
            if (!ext.isDirectory()) ext.mkdirs();
            File home = Kernel.home(c);
            File ik = new File(home, "ikernel.log");
            if (ik.isFile() && ik.length() > 0) {
                copyTail(ik, new File(ext, "prev_ikernel.log"), MAX_TAIL_BYTES);
            }
            File gp = new File(home, "gpu-host.log");
            if (gp.isFile() && gp.length() > 0) {
                copyTail(gp, new File(ext, "prev_gpu-host.log"), MAX_TAIL_BYTES);
            }
        } catch (Throwable t) {
            Log.w(TAG, "archivePreBootLogs failed", t);
        }
    }

    @Override
    public void onReceive(Context context, Intent intent) {
        if (intent == null || intent.getAction() == null) return;
        final String action = intent.getAction();
        if (ACTION_SET_CARPLAY_TRACE.equals(action)) {
            boolean on = intent.getBooleanExtra("enabled", true);
            boolean clear = intent.getBooleanExtra("clear", false);
            if (clear) CarPlayTrace.clear(context.getApplicationContext());
            boolean res = CarPlayTrace.setEnabled(context.getApplicationContext(), on);
            Log.i(TAG, "DiagReceiver ACTION_SET_CARPLAY_TRACE enabled=" + res + " clear=" + clear);
            return;
        }
        if (!ACTION_DUMP_DIAG.equals(action) && !ACTION_RUN_VT_SELFTEST.equals(action)) return;
        final PendingResult pending = goAsync();
        new Thread(() -> {
            try {
                if (ACTION_RUN_VT_SELFTEST.equals(action)) {
                    runVtSelfTest(context.getApplicationContext());
                } else {
                    dumpAll(context.getApplicationContext());
                }
            } catch (Throwable t) {
                Log.e(TAG, "DiagReceiver action failed: " + action, t);
            } finally {
                pending.finish();
            }
        }, "idroid-diag-dump").start();
    }

    private static void runVtSelfTest(Context c) throws Exception {
        HostVideoEncoder.getInstance().start();
        File ext = c.getExternalFilesDir("diag");
        if (ext == null) return;
        if (!ext.isDirectory()) ext.mkdirs();
        File outLog = new File(ext, "vt_selftest.txt");
        outLog.delete();

        File home = Kernel.home(c);
        File root = new File(home, "root");
        GuestFiles.install(c, root);
        File scratch = new File(home, "vt_selftest_shm");
        scratch.mkdirs();
        String ikernel = c.getApplicationInfo().nativeLibraryDir + "/libikernel.so";
        Process p = new ProcessBuilder(
                ikernel,
                "--scratch", scratch.getPath(),
                "--panel-port", "27142",
                "--root", root.getPath(),
                "/usr/libexec/idroid-vt-selftest")
                .directory(home)
                .redirectErrorStream(true)
                .redirectOutput(outLog)
                .start();
        boolean done = p.waitFor(25, java.util.concurrent.TimeUnit.SECONDS);
        if (!done) {
            p.destroyForcibly();
        }
        int rc = done ? p.exitValue() : -999;
        try (FileOutputStream fos = new FileOutputStream(outLog, true)) {
            fos.write(("\nEXIT_CODE=" + rc + "\n").getBytes(StandardCharsets.UTF_8));
        }
        Log.i(TAG, "vt-selftest finished rc=" + rc);
    }

    static void dumpAll(Context c) throws IOException {
        File ext = c.getExternalFilesDir("diag");
        if (ext == null) return;
        if (!ext.isDirectory()) ext.mkdirs();
        File doneMarker = new File(ext, "DONE.txt");
        doneMarker.delete();

        File home = Kernel.home(c);
        File root = new File(home, "root");

        String[] topLogs = {
                "ikernel.log", "gpu-host.log", "gpu-probe.log",
                "fwprep.log", "fwprep-job.log", "ikernel.args", "gpu-host.args",
                CarPlayTrace.HOST_LOG, CarPlayTrace.KERNEL_LOG
        };
        for (String name : topLogs) {
            File src = new File(home, name);
            if (src.isFile()) {
                copyTail(src, new File(ext, name), MAX_TAIL_BYTES);
            }
        }

        // CrashReporter logs
        File crashOut = new File(ext, "crash");
        crashOut.mkdirs();
        String[] crashDirs = {
                "private/var/mobile/Library/Logs/CrashReporter",
                "private/var/root/Library/Logs/CrashReporter"
        };
        for (String rel : crashDirs) {
            File dir = new File(root, rel);
            File[] files = dir.listFiles(File::isFile);
            if (files == null) continue;
            Arrays.sort(files, (a, b) -> Long.compare(b.lastModified(), a.lastModified()));
            String tag = rel.contains("/mobile/") ? "mobile_" : "root_";
            for (int i = 0; i < Math.min(files.length, 30); i++) {
                copyTail(files[i], new File(crashOut, tag + files[i].getName()), 2L << 20);
            }
        }

        // Unified logging tracev3 (check both /private/var/db/diagnostics and /private/var/log/diagnostics)
        File traceOut = new File(ext, "trace");
        traceOut.mkdirs();
        String[] traceDirs = {
                "private/var/db/diagnostics/Persist",
                "private/var/db/diagnostics/Special",
                "private/var/db/diagnostics/HighVolume",
                "private/var/log/diagnostics/Persist",
                "private/var/log/diagnostics/Special"
        };
        for (String rel : traceDirs) {
            File dir = new File(root, rel);
            File[] files = dir.listFiles(File::isFile);
            if (files == null) continue;
            Arrays.sort(files, (a, b) -> Long.compare(b.lastModified(), a.lastModified()));
            String prefix = rel.replace('/', '_') + "_";
            for (int i = 0; i < Math.min(files.length, 4); i++) {
                copyTail(files[i], new File(traceOut, prefix + files[i].getName()), MAX_TAIL_BYTES);
            }
        }

        // Inspect guest binaries & launchd plist jobs relevant to CarPlay video + widgets + xpcproxy
        StringBuilder sb = new StringBuilder();
        sb.append("home=").append(home.getPath()).append("\n");
        File[] homeList = home.listFiles();
        if (homeList != null) {
            for (File f : homeList) {
                sb.append("  home/").append(f.getName()).append(" len=").append(f.length())
                        .append(" mtime=").append(f.lastModified()).append("\n");
            }
        }
        String[] probeBins = {
                "usr/libexec/airplayd",
                "usr/sbin/airplayd",
                "System/Library/CoreServices/airplayd",
                "usr/libexec/videocodecd",
                "usr/libexec/chronod",
                "System/Library/PrivateFrameworks/ChronoCore.framework/Support/chronod",
                "usr/libexec/linkd",
                "usr/libexec/pkd",
                "usr/libexec/carkitd",
                "usr/libexec/accessoryd",
                "usr/libexec/idroid-bt",
                "usr/lib/dyld"
        };
        File hdrDir = new File(ext, "headers");
        hdrDir.mkdirs();
        for (String rel : probeBins) {
            File bf = new File(root, rel);
            sb.append("bin ").append(rel).append(": exists=").append(bf.isFile())
                    .append(" len=").append(bf.length()).append("\n");
            if (bf.isFile()) {
                copyHead(bf, new File(hdrDir, rel.replace('/', '_') + ".hdr"), 16384);
            }
        }

        // Dump launchd.plist keys matching airplay, video, chrono, widget, link, biome, duet, pkd, car, powerlog
        try {
            File cache = new File(root, "System/Library/xpc/launchd.plist");
            if (cache.isFile()) {
                Object parsed = BPlist.parse(readSmall(cache));
                if (parsed instanceof Map) {
                    Object lds = ((Map<?, ?>) parsed).get("LaunchDaemons");
                    if (lds instanceof Map) {
                        sb.append("\n=== Active launchd.plist LaunchDaemons (" + ((Map<?, ?>) lds).size() + ") ===\n");
                        for (Map.Entry<?, ?> e : ((Map<?, ?>) lds).entrySet()) {
                            String k = String.valueOf(e.getKey());
                            sb.append("JOB: ").append(k).append(" -> ").append(String.valueOf(e.getValue())).append("\n");
                        }
                    }
                }
            }
            File origCache = new File(root, "System/Library/xpc/launchd.plist.orig");
            if (origCache.isFile()) {
                Object parsedOrig = BPlist.parse(readSmall(origCache));
                if (parsedOrig instanceof Map) {
                    Object lds = ((Map<?, ?>) parsedOrig).get("LaunchDaemons");
                    if (lds instanceof Map) {
                        sb.append("\n=== Orig launchd.plist.orig matching CarPlay/Widget/Video/Powerlog ===\n");
                        for (Map.Entry<?, ?> e : ((Map<?, ?>) lds).entrySet()) {
                            String k = String.valueOf(e.getKey());
                            String kl = k.toLowerCase();
                            if (kl.contains("airplay") || kl.contains("video") || kl.contains("chrono")
                                    || kl.contains("widget") || kl.contains("link") || kl.contains("biome")
                                    || kl.contains("duet") || kl.contains("pkd") || kl.contains("pluginkit")
                                    || kl.contains("car") || kl.contains("powerlog") || kl.contains("runningboard")
                                    || kl.contains("extension") || kl.contains("siri") || kl.contains("iap")
                                    || kl.contains("accessory") || kl.contains("media")) {
                                sb.append("ORIG_JOB: ").append(k).append(" -> ").append(String.valueOf(e.getValue())).append("\n");
                            }
                        }
                    }
                }
            }
            File stampCp = new File(root, "System/Library/xpc/.launchd.carplay");
            if (stampCp.isFile()) {
                sb.append("\n=== .launchd.carplay ===\n")
                        .append(new String(readSmall(stampCp), StandardCharsets.UTF_8)).append("\n");
            }
            File resolv = new File(root, "private/var/run/resolv.conf");
            if (resolv.isFile()) {
                sb.append("=== resolv.conf ===\n")
                        .append(new String(readSmall(resolv), StandardCharsets.UTF_8)).append("\n");
            }
            File launchdDb = new File(root, "private/var/db/com.apple.xpc.launchd");
            File[] disFiles = launchdDb.listFiles();
            if (disFiles != null) {
                for (File df : disFiles) {
                    if (df.isFile() && df.getName().startsWith("disabled") && df.getName().endsWith(".plist")) {
                        sb.append("=== ").append(df.getName()).append(" (len=").append(df.length()).append(") ===\n");
                        byte[] db = readSmall(df);
                        if (BPlist.isBinaryPlist(db)) {
                            sb.append(String.valueOf(BPlist.parse(db))).append("\n");
                        } else {
                            sb.append(new String(db, StandardCharsets.UTF_8)).append("\n");
                        }
                    }
                }
            }
        } catch (Throwable t) {
            sb.append("launchd parse err: ").append(t).append("\n");
        }

        try (FileOutputStream fos = new FileOutputStream(new File(ext, "guest_inspect.txt"))) {
            fos.write(sb.toString().getBytes(StandardCharsets.UTF_8));
        }
        try (FileOutputStream fos = new FileOutputStream(doneMarker)) {
            fos.write(("OK " + System.currentTimeMillis() + "\n").getBytes(StandardCharsets.UTF_8));
        }
        Log.i(TAG, "DiagReceiver dumpAll completed -> " + ext.getPath());
    }

    private static byte[] readSmall(File f) throws IOException {
        byte[] buf = new byte[(int) f.length()];
        try (FileInputStream in = new FileInputStream(f)) {
            int off = 0;
            while (off < buf.length) {
                int n = in.read(buf, off, buf.length - off);
                if (n <= 0) break;
                off += n;
            }
        }
        return buf;
    }

    private static void copyHead(File src, File dst, int maxBytes) throws IOException {
        try (FileInputStream in = new FileInputStream(src);
             FileOutputStream out = new FileOutputStream(dst)) {
            byte[] buf = new byte[Math.min(maxBytes, (int) Math.max(0L, src.length()))];
            int n = in.read(buf);
            if (n > 0) out.write(buf, 0, n);
        }
    }

    private static void copyTail(File src, File dst, long maxBytes) throws IOException {
        try (RandomAccessFile raf = new RandomAccessFile(src, "r");
             FileOutputStream out = new FileOutputStream(dst)) {
            long len = raf.length();
            long from = Math.max(0L, len - maxBytes);
            raf.seek(from);
            byte[] buf = new byte[65536];
            int n;
            while ((n = raf.read(buf)) > 0) {
                out.write(buf, 0, n);
            }
        }
    }
}
