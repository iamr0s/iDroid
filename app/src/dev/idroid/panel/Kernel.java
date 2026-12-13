// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.File;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.net.Socket;

/**
 * iOS on this device: ikernel (the native library libikernel.so of this package, an
 * executable) running the firmware in the app's data directory, launchd first. Its
 * processes are children of the app's process and share its identity and sandbox. So is
 * the GPU's host (Gpu), started before them where the device has a GPU for it.
 */
final class Kernel {
    private static final String TAG = "iDroid";
    private static Process process;  // the first ikernel process (launchd), if this app process started it

    enum State { NO_FIRMWARE, RUNNING, FAILED }

    private Kernel() { }

    static File home(Context c) {
        return c.getFilesDir();
    }

    /** Is the firmware's root file system in place (scripts/demo.sh puts it there)? */
    static boolean hasFirmware(Context c) {
        return new File(home(c), "root/sbin/launchd").exists();
    }

    /** Boots iOS unless it is running already (from this or an earlier app process). */
    static synchronized State boot(Context c) {
        if (!hasFirmware(c)) return State.NO_FIRMWARE;
        if (process != null && process.isAlive()) return State.RUNNING;
        if (panelAnswers()) return State.RUNNING;
        killAll();  // what is left of a boot that no longer serves the panel
        DiagReceiver.archivePreBootLogs(c);
        File home = home(c);
        new File(home, "ikernel.reboot").delete();
        HomeReady.forget(c);  // the new system says again when its Home Screen is up
        String ikernel = c.getApplicationInfo().nativeLibraryDir + "/libikernel.so";
        java.util.List<String> cmd = new java.util.ArrayList<>();
        cmd.add(ikernel);
        cmd.add("--root");
        cmd.add(new File(home, "root").getPath());
        GuestFiles.install(c, new File(home, "root"));  // the speaker's driver, the app installer, an 8-bit framebuffer
        cmd.addAll(Gpu.start(c, home));  // hardware rendering, where the GPU's host starts
        cmd.addAll(lines(new File(home, "ikernel.args")));
        java.util.List<String> program = lines(new File(home, "ikernel.run"));
        if (program.isEmpty()) cmd.add("/sbin/launchd"); else cmd.addAll(program);
        try {
            ProcessBuilder pb = new ProcessBuilder(cmd)
                    .directory(home)
                    .redirectErrorStream(true)
                    .redirectOutput(new File(home, "ikernel.log"));
            String btMac = HostShizuku.resolveBluetoothMac(c);
            if (HostShizuku.isValidHardwareMac(btMac)) {
                pb.environment().put("IDROID_BT_MAC", btMac);
            }
            process = pb.start();
            Log.i(TAG, "booted: " + ikernel + (HostShizuku.isValidHardwareMac(btMac) ? " (btMac=" + btMac + ")" : ""));
            return State.RUNNING;
        } catch (IOException e) {
            Log.e(TAG, "cannot start ikernel", e);
            return State.FAILED;
        }
    }

    /**
     * For debugging, two files beside the root, absent normally, one argument per line:
     * ikernel.args, options for ikernel (tracing and the like), and ikernel.run, a guest
     * program and its arguments to run instead of launchd (a test, in the app's sandbox).
     * (A third, gpu-host.args, is the GPU's host's: Gpu.)
     */
    static java.util.List<String> lines(File f) {
        java.util.List<String> args = new java.util.ArrayList<>();
        if (!f.exists()) return args;
        try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(f))) {
            for (String line; (line = r.readLine()) != null; )
                if (!line.trim().isEmpty()) args.add(line.trim());
        } catch (IOException e) {
            Log.w(TAG, "cannot read " + f, e);
        }
        return args;
    }

    /** Watches launchd for guest Power Off ('H' / "halt") or Restart ('R' / "reboot", #648). */
    static void watchEnd(final Context c, final Runnable onHalt) {
        final Process p;
        synchronized (Kernel.class) { p = process; }
        if (p == null) return;
        Thread watcher = new Thread(() -> {
            int code;
            try {
                code = p.waitFor();
            } catch (InterruptedException e) {
                return;
            }
            synchronized (Kernel.class) {
                if (process != p) return;
                process = null;
            }
            File flag = new File(home(c), "ikernel.reboot");
            java.util.List<String> action = lines(flag);
            flag.delete();
            String what = action.isEmpty() ? "" : action.get(0);
            if ("reboot".equals(what) || code == 'R') {
                Log.i(TAG, "guest requested restart");
                boot(c);
                watchEnd(c, onHalt);
            } else if ("halt".equals(what) || code == 'H') {
                Log.i(TAG, "guest requested power off");
                shutdown();
                if (onHalt != null) onHalt.run();
            }
        }, "ikernel-end");
        watcher.setDaemon(true);
        watcher.start();
    }

    /** Powers the phone off: ends every guest process. */
    static synchronized void shutdown() {
        killAll();
        process = null;
    }

    private static boolean panelAnswers() {
        try (Socket s = new Socket()) {
            s.connect(new InetSocketAddress("127.0.0.1", PanelLink.PORT), 300);
            s.setSoTimeout(300);
            java.io.InputStream in = s.getInputStream();
            byte[] hdr = new byte[4];
            int got = 0;
            while (got < 4) {
                int r = in.read(hdr, got, 4 - got);
                if (r < 0) return false;
                got += r;
            }
            int magic = (hdr[0] & 0xff) | ((hdr[1] & 0xff) << 8)
                    | ((hdr[2] & 0xff) << 16) | ((hdr[3] & 0xff) << 24);
            return magic == 0x57504449 /* 'IDPW' */ || magic == 0x42464449 /* 'IDFB' */;
        } catch (IOException e) {
            return false;
        }
    }

    /**
     * Every guest process is an ikernel process of this app (others are not visible in
     * /proc); the GPU's host and its helpers go with them.
     */
    /**
     * Ends what a boot left: iOS's processes at once, then the GPU's host with SIGTERM, which it
     * takes as a quiesce, writing its pipeline cache, so the next boot does not compile again what
     * this one did (seconds of stalls on a driver whose creates are slow). A host that has not
     * ended in HOST_EXIT_MS is killed. Not on the main thread: boot's callers run it on their own.
     */
    private static void killAll() {
        File[] entries = new File("/proc").listFiles();
        if (entries == null) return;
        int self = android.os.Process.myPid();
        java.util.List<Integer> hosts = new java.util.ArrayList<>();
        for (File e : entries) {
            int pid;
            try {
                pid = Integer.parseInt(e.getName());
            } catch (NumberFormatException x) {
                continue;
            }
            if (pid == self) continue;
            try {
                String exe = Os.readlink("/proc/" + pid + "/exe");
                if (exe.endsWith("/libikernel.so")) {
                    android.os.Process.killProcess(pid);
                } else if (exe.endsWith("/" + Gpu.HOST)) {
                    hosts.add(pid);
                } else {
                    for (String program : Gpu.PROGRAMS)
                        if (exe.endsWith("/" + program)) android.os.Process.killProcess(pid);
                }
            } catch (ErrnoException x) {
                // not ours, or gone
            }
        }
        for (int pid : hosts) {
            try {
                Os.kill(pid, android.system.OsConstants.SIGTERM);
            } catch (ErrnoException x) {
                // gone
            }
        }
        long deadline = android.os.SystemClock.uptimeMillis() + HOST_EXIT_MS;
        for (int pid : hosts) {
            while (new File("/proc/" + pid).exists() && android.os.SystemClock.uptimeMillis() < deadline) {
                try {
                    Thread.sleep(50);
                } catch (InterruptedException x) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
            if (new File("/proc/" + pid).exists()) android.os.Process.killProcess(pid);
        }
    }

    /** How long the GPU's host may take to write its caches and end (killAll). */
    private static final long HOST_EXIT_MS = 3000;
}
