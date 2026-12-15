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
 * from a computer, the installer and DNS daemons, and the optional camera provider.
 * The app also installs the managed preference for an 8-bit framebuffer.
 */
final class GuestFiles {
    private static final String TAG = "iDroid";

    private GuestFiles() { }

    static void install(Context c, File root, boolean enableCamera) {
        Device device = Device.current(c);
        if (device == Device.MAC) {
            copy(c, "assets/audio-mac/iDroidAudio.driver/", new File(root, "Library/Audio/Plug-Ins/HAL/iDroidAudio.driver"));
            copy(c, "assets/daemons-mac/", new File(root, "usr/libexec"));
            daemonJobs(c, root);
            timeZone(root, device);
            registry(c, root);
            return;
        }
        if (!device.ios()) {  // the daemons and the driver are built for iOS
            // fwprep's part of an update all the same: its daemon lists and the cache's code
            // patches for a root an older build prepared (iDroid's own jobs it leaves out there).
            daemonJobs(c, root);
            registry(c, root);
            return;
        }
        if (device == Device.PHONE) MicLink.prepare(c, root.getParentFile());
        copy(c, "assets/audio/iDroidAudio.driver/", new File(root, "Library/Audio/Plug-Ins/HAL/iDroidAudio.driver"));
        int daemonsUpdated = copy(c, "assets/daemons/", new File(root, "usr/libexec"));
        if (daemonsUpdated > 0) {
            new File(root, "System/Library/xpc/.launchd.carplay").delete();
        }
        daemonJobs(c, root);
        applyCarPlayAndBluetoothOverlay(root);
        syncNetworkServices(root);
        ensureResolvConf(root);
        shallowFramebuffer(root);
        carplayDisplayPrefs(root);
        enableWifi5GhzAutoJoin(root);
        transcodeCarPlayWallpapers(root);
        flushBlackCarPlayWallpaperCache(root);
        timeZone(root, device);
        registry(c, root);
        if (enableCamera) camera(c, root);
    }

    private static void camera(Context c, File root) {
        File staging = new File(c.getFilesDir(), "camera-provider");
        if (copy(c, "assets/camera/", staging) == 0) return;
        try {
            // With a "Back Ultra Wide Camera": the back camera at its widest zoom (0.6x on a Galaxy S24 Ultra).
            org.json.JSONObject lenses = CameraLink.capabilities(c);
            File inventory = new File(c.getFilesDir(), "camera-capabilities.json");
            android.util.AtomicFile file = new android.util.AtomicFile(inventory);
            FileOutputStream out = file.startWrite();
            try {
                out.write(lenses.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8));
                file.finishWrite(out);
            } catch (IOException e) {
                file.failWrite(out);
                throw e;
            }
            if (lenses.length() == 0) return;
            File fwprep = new File(c.getApplicationInfo().nativeLibraryDir, "libfwprep.so");
            Process p = new ProcessBuilder(fwprep.getPath(), "camera", root.getPath(),
                    new File(staging, "ISP.mediacapture").getPath(), inventory.getPath())
                    .redirectErrorStream(true)
                    .redirectOutput(new File(c.getFilesDir(), "fwprep-camera.log")).start();
            if (!p.waitFor(30, java.util.concurrent.TimeUnit.SECONDS)) {
                p.destroyForcibly();
                Log.w(TAG, "Camera preparation timed out");
            } else if (p.exitValue() != 0) Log.w(TAG, "Camera preparation failed (files/fwprep-camera.log)");
        } catch (IOException | android.hardware.camera2.CameraAccessException | org.json.JSONException | SecurityException e) {
            Log.w(TAG, "Cannot prepare camera", e);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    /**
     * Follow Android's time zone. /var/db/timezone/localtime names the zone, as the firmware's
     * own Settings writes it (a link into /var/db/timezone/zoneinfo, which tzinit points at the
     * system's zone data). `fwprep data` makes a Data volume with UTC there; without this the
     * status bar's clock is the phone's less its offset from UTC. Set at every boot, so that a
     * zone Android changed to while the guest was off holds at the next. A zone the firmware's data
     * does not have leaves the link as it is.
     */
    private static void timeZone(File root, Device device) {
        String zone = java.util.TimeZone.getDefault().getID();
        if (!zone.matches("[A-Za-z0-9_+-]+(/[A-Za-z0-9_+-]+)*")) return;
        if (!new File(root, "usr/share/zoneinfo.default/" + zone).isFile()) {
            Log.w(TAG, "Guest zone data has no " + zone + ": its time zone stays as it is");
            return;
        }
        String target = "/var/db/timezone/zoneinfo/" + zone;
        setTimeZoneLink(new File(root, "private/var/db/timezone/localtime"), target);
        // macOS seeds /etc/localtime as a separate link directly to US/Pacific.
        // The menu bar and date read that link even when the one above is current.
        if (device == Device.MAC) setTimeZoneLink(new File(root, "private/etc/localtime"), target);
    }

    private static void setTimeZoneLink(File link, String target) {
        try {
            if (target.equals(android.system.Os.readlink(link.getPath()))) return;
        } catch (android.system.ErrnoException e) {
            // No link yet, or not a link: made below.
        }
        try {
            File fresh = new File(link.getPath() + ".new");
            fresh.delete();
            link.getParentFile().mkdirs();
            android.system.Os.symlink(target, fresh.getPath());
            android.system.Os.rename(fresh.getPath(), link.getPath());
        } catch (android.system.ErrnoException e) {
            Log.w(TAG, "cannot set guest time zone at " + link, e);
        }
    }

    /**
     * The IOKit registry of this build's fwprep: `fwprep registry -root` makes it again when an
     * older one made it, from the device tree the root keeps, or, in a root installed before
     * it kept one, from the download's or by updating the existing registry in place.
     */
    private static void registry(Context c, File root) {
        File fwprep = new File(c.getApplicationInfo().nativeLibraryDir, "libfwprep.so");
        if (!fwprep.exists()) return;
        File tree = new File(FirmwareDownload.dir(c), Device.current(c).deviceTree());
        java.util.List<String> cmd = new java.util.ArrayList<>(
                Arrays.asList(fwprep.getPath(), "registry", "-root", root.getPath()));
        if (tree.exists()) cmd.add(tree.getPath());
        try {
            Process p = new ProcessBuilder(cmd)
                    .redirectErrorStream(true)
                    .redirectOutput(new File(root.getParentFile(), "fwprep-registry.log"))
                    .start();
            if (!p.waitFor(30, java.util.concurrent.TimeUnit.SECONDS)) p.destroy();
            else if (p.exitValue() != 0) Log.w(TAG, "fwprep registry failed (files/fwprep-registry.log)");
        } catch (IOException e) {
            Log.w(TAG, "cannot make the registry again", e);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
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

    /**
     * fwprep owns the job cache, which a firmware install replaces: `fwprep job` decides what
     * a root needs (an older prune version, a missing stamp, iDroid's jobs, the guest daemons
     * present) and changes nothing where it is current, so it runs before every boot.
     */
    private static void ensureResolvConf(File root) {
        String content = "nameserver 127.0.0.1\n";
        File runResolv = new File(root, "private/var/run/resolv.conf");
        try {
            File parent = runResolv.getParentFile();
            if (parent != null && !parent.isDirectory()) parent.mkdirs();
            if (!runResolv.isFile()
                    || !content.equals(new String(readAll(runResolv), java.nio.charset.StandardCharsets.UTF_8))) {
                File tmp = new File(runResolv.getPath() + ".new");
                try (OutputStream out = new FileOutputStream(tmp)) {
                    out.write(content.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                }
                tmp.setReadable(true, false);
                tmp.renameTo(runResolv);
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot write resolv.conf", e);
        }
        File etcResolv = new File(root, "private/etc/resolv.conf");
        try {
            File etcDir = etcResolv.getParentFile();
            if (etcDir != null && !etcDir.isDirectory()) etcDir.mkdirs();
            if (!etcResolv.exists()) {
                try {
                    android.system.Os.symlink("../var/run/resolv.conf", etcResolv.getPath());
                } catch (Throwable t) {
                    try (OutputStream out = new FileOutputStream(etcResolv)) {
                        out.write(content.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                    }
                    etcResolv.setReadable(true, false);
                }
            }
        } catch (Throwable e) {
            Log.w(TAG, "cannot ensure etc/resolv.conf", e);
        }
    }

    private static boolean hasCurrentCarPlayStamp(File root) {
        File overlayStamp = new File(root, "System/Library/xpc/.launchd.carplay");
        if (!overlayStamp.isFile()) return false;
        try {
            return CARPLAY_BT_STAMP.equals(
                    new String(readAll(overlayStamp), java.nio.charset.StandardCharsets.ISO_8859_1));
        } catch (IOException e) {
            return false;
        }
    }

    private static void daemonJobs(Context c, File root) {
        File launchdCache = new File(root, "System/Library/xpc/launchd.plist");
        File launchdOrig = new File(root, "System/Library/xpc/launchd.plist.orig");
        if (!launchdCache.exists() && !launchdOrig.exists()) return;
        File prunedStamp = new File(root, "System/Library/xpc/.launchd.pruned");
        if (hasCurrentCarPlayStamp(root) && launchdCache.isFile() && prunedStamp.isFile()) {
            return;
        }
        try {
            File fwprep = new File(c.getApplicationInfo().nativeLibraryDir, "libfwprep.so");
            if (!fwprep.exists()) {
                Log.w(TAG, "no fwprep in this build: cannot register guest daemons");
                return;
            }
            // When our overlay stamp changes and launchd.plist.orig is present, clear .launchd.pruned
            // so fwprep rebuilds launchd.plist cleanly from launchd.plist.orig with its exact baseline.
            if (!hasCurrentCarPlayStamp(root) && launchdOrig.isFile()) {
                prunedStamp.delete();
            }
            File dnsBin = new File(root, "usr/libexec/idroid-dns");
            File dnsHold = new File(root, "usr/libexec/.idroid-dns.hold");
            boolean heldDns = dnsBin.isFile() && dnsBin.renameTo(dnsHold);
            long beforeMtime = launchdCache.lastModified();
            long beforeLen = launchdCache.length();
            try {
                Process p = new ProcessBuilder(fwprep.getPath(), "job", "-root", root.getPath())
                        .redirectErrorStream(true)
                        .redirectOutput(new File(root.getParentFile(), "fwprep-job.log"))
                        .start();
                if (!p.waitFor(30, java.util.concurrent.TimeUnit.SECONDS)) p.destroy();
                else if (p.exitValue() != 0) Log.w(TAG, "fwprep job failed (files/fwprep-job.log)");
            } finally {
                if (heldDns) dnsHold.renameTo(dnsBin);
            }
            if (launchdCache.lastModified() != beforeMtime || launchdCache.length() != beforeLen) {
                new File(root, "System/Library/xpc/.launchd.carplay").delete();
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot register guest daemons", e);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    private static final String CARPLAY_BT_STAMP = "carplay-bt-v32\n";
    private static final String[] PRUNED_NOISY_DAEMON_KEYS = {};
    private static final String[] DISABLED_DAEMON_LABELS = {
            "com.apple.bluetoothd",
    };
    // Only layer the CarPlay / iAP2 daemons that upstream fwprep disabled; leave all daemons
    // already managed by fwprep (launchdReenabledLabels, launchdCoreKeepLabels, chronod, linkd,
    // nanoregistryd, tccd, etc.) untouched as fwprep configured them (MachServices-only on-demand).
    private static final String[] REENABLED_CARPLAY_KEYS = {
            "/System/Library/LaunchDaemons/com.apple.accessoryd.plist",
            "/System/Library/LaunchDaemons/com.apple.caraccessoryd.plist",
            "/System/Library/LaunchDaemons/com.apple.carkitd.plist",
            "/System/Library/LaunchDaemons/com.apple.iapd.plist",
            "/System/Library/LaunchDaemons/com.apple.rapportd.plist",
    };
    private static final String[] REENABLED_CARPLAY_LABELS = {
            "com.apple.accessoryd",
            "com.apple.caraccessoryd",
            "com.apple.carkitd",
            "com.apple.iapd",
            "com.apple.rapportd",
            "com.apple.mDNSResponder.reloaded",
            "dev.idroid.bt",
            "dev.idroid.dns",
            "dev.idroid.location",
    };
    private static final String[] DEFAULT_BT_MACH_SERVICES = {
            "com.apple.server.bluetooth.general.xpc",
            "com.apple.server.bluetooth.le.att.xpc",
            "com.apple.server.bluetooth.le.pipe.xpc",
            "com.apple.server.bluetooth.classic.xpc",
            "com.apple.server.bluetooth.bbprovider.xpc",
            "com.apple.server.bluetooth",
            "dev.idroid.bt.service",
    };
    private static final String[] EXCLUDED_NSXPC_BT_SERVICES = {
            "com.apple.bluetooth.xpc",
            "com.apple.bluetooth.cloudkit.xpc",
            "com.apple.wirelessproxd",
            "com.apple.ExposureNotification",
            "com.apple.usernotifications.delegate.com.apple.ExposureNotification.UserNotification",
            "com.apple.ULLAConcierge.xpc.diagnostics",
    };

    @SuppressWarnings("unchecked")
    private static void applyCarPlayAndBluetoothOverlay(File root) {
        File btBin = new File(root, "usr/libexec/idroid-bt");
        File cache = new File(root, "System/Library/xpc/launchd.plist");
        if (!btBin.exists() || !cache.exists()) return;
        try {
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

            for (String key : REENABLED_CARPLAY_KEYS) {
                Object rawJob = (origLds != null) ? origLds.get(key) : null;
                if (!(rawJob instanceof java.util.Map)) {
                    File diskPlist = new File(root, key.startsWith("/") ? key.substring(1) : key);
                    if (diskPlist.isFile()) {
                        try { rawJob = BPlist.parse(readAll(diskPlist)); } catch (IOException ignored) { }
                    }
                }
                if (rawJob instanceof java.util.Map) {
                    java.util.Map<String, Object> job = new java.util.LinkedHashMap<>((java.util.Map<String, Object>) rawJob);
                    job.remove("RunAtLoad");
                    job.remove("KeepAlive");
                    // Preserve LaunchEvents on CarPlay/iAP2 daemons (e.g. caraccessoryd's
                    // com.apple.carkit.carplay-attached and carkitd's bluetooth.connections).
                    lds.put(key, job);
                }
            }
            Object lasRaw = doc.get("LaunchAgents");
            if (lasRaw instanceof java.util.Map) {
                ((java.util.Map<String, Object>) lasRaw).remove("/System/Library/LaunchAgents/com.apple.routined.plist");
            }

            java.util.Map<String, Object> btServices = new java.util.LinkedHashMap<>();
            for (String svc : DEFAULT_BT_MACH_SERVICES) btServices.put(svc, Boolean.TRUE);
            String btdKey = "/System/Library/LaunchDaemons/com.apple.bluetoothd.plist";
            Object btdSource = origLds != null && origLds.get(btdKey) != null ? origLds.get(btdKey) : lds.get(btdKey);
            if (btdSource instanceof java.util.Map) {
                Object ms = ((java.util.Map<String, Object>) btdSource).get("MachServices");
                if (ms instanceof java.util.Map) btServices.putAll((java.util.Map<String, Object>) ms);
            }
            for (String excl : EXCLUDED_NSXPC_BT_SERVICES) btServices.remove(excl);
            btServices.put("dev.idroid.bt.service", Boolean.TRUE);
            lds.remove(btdKey);
            for (String noisyKey : PRUNED_NOISY_DAEMON_KEYS) lds.remove(noisyKey);

            java.util.Map<String, Object> btJob = new java.util.LinkedHashMap<>();
            btJob.put("Label", "dev.idroid.bt");
            btJob.put("ProgramArguments", new java.util.ArrayList<Object>(Arrays.asList("/usr/libexec/idroid-bt")));
            btJob.put("UserName", "mobile");
            btJob.put("RunAtLoad", Boolean.TRUE);
            btJob.put("KeepAlive", Boolean.TRUE);
            btJob.put("MachServices", btServices);
            lds.put("/System/Library/LaunchDaemons/dev.idroid.bt.plist", btJob);

            // Keep com.apple.dnssd.service on native mDNSResponder so Bonjour
            // (_carplay-ctrl._tcp / _airplay._tcp) works natively on en0, while idroid-dns
            // (--no-dnssd) serves 127.0.0.1:53 -> net.idroid.resolve4 and publishes en1 WAN.
            new File(root, "System/Library/LaunchDaemons/dev.idroid.dns.plist").delete();
            File dnsBin = new File(root, "usr/libexec/idroid-dns");
            if (dnsBin.isFile()) {
                java.util.Map<String, Object> dnsJob = new java.util.LinkedHashMap<>();
                dnsJob.put("Label", "dev.idroid.dns");
                dnsJob.put("ProgramArguments", new java.util.ArrayList<Object>(
                        Arrays.asList("/usr/libexec/idroid-dns", "--no-dnssd")));
                dnsJob.put("RunAtLoad", Boolean.TRUE);
                dnsJob.put("KeepAlive", Boolean.TRUE);
                lds.put("/System/Library/LaunchDaemons/dev.idroid.dns.plist", dnsJob);
            } else {
                lds.remove("/System/Library/LaunchDaemons/dev.idroid.dns.plist");
            }
            File locBin = new File(root, "usr/libexec/idroid-location");
            if (locBin.isFile()) {
                java.util.Map<String, Object> locJob = new java.util.LinkedHashMap<>();
                locJob.put("Label", "dev.idroid.location");
                locJob.put("ProgramArguments", new java.util.ArrayList<Object>(
                        Arrays.asList("/usr/libexec/idroid-location")));
                locJob.put("UserName", "root");
                locJob.put("RunAtLoad", Boolean.TRUE);
                java.util.Map<String, Object> keepAlive = new java.util.LinkedHashMap<>();
                keepAlive.put("SuccessfulExit", Boolean.FALSE);
                locJob.put("KeepAlive", keepAlive);
                locJob.put("ProcessType", "Background");
                lds.put("/System/Library/LaunchDaemons/dev.idroid.location.plist", locJob);
            } else {
                lds.remove("/System/Library/LaunchDaemons/dev.idroid.location.plist");
            }
            String mdnsKey = "/System/Library/LaunchDaemons/com.apple.mDNSResponder.plist";
            Object mdnsRaw = lds.get(mdnsKey);
            if (!(mdnsRaw instanceof java.util.Map) && origLds != null) mdnsRaw = origLds.get(mdnsKey);
            if (!(mdnsRaw instanceof java.util.Map)) {
                File diskMdns = new File(root, "System/Library/LaunchDaemons/com.apple.mDNSResponder.plist");
                if (diskMdns.isFile()) {
                    try { mdnsRaw = BPlist.parse(readAll(diskMdns)); } catch (IOException ignored) { }
                }
            }
            if (mdnsRaw instanceof java.util.Map) {
                java.util.Map<String, Object> mdnsJob = new java.util.LinkedHashMap<>((java.util.Map<String, Object>) mdnsRaw);
                java.util.Map<String, Object> mdnsSvcs = new java.util.LinkedHashMap<>();
                Object curMs = mdnsJob.get("MachServices");
                if (curMs instanceof java.util.Map) mdnsSvcs.putAll((java.util.Map<String, Object>) curMs);
                mdnsSvcs.put("com.apple.dnssd.service", Boolean.TRUE);
                mdnsJob.put("MachServices", mdnsSvcs);
                lds.put(mdnsKey, mdnsJob);
            }

            byte[] outBytes = BPlist.write(doc);
            File tmpCache = new File(cache.getPath() + ".tmp");
            try (OutputStream out = new FileOutputStream(tmpCache)) {
                out.write(outBytes);
            }
            if (!tmpCache.renameTo(cache)) throw new IOException("cannot replace launchd.plist");

            patchAllDisabledPlists(new File(root, "private/var/db/com.apple.xpc.launchd"));
            try (OutputStream out = new FileOutputStream(overlayStamp)) {
                out.write(CARPLAY_BT_STAMP.getBytes(java.nio.charset.StandardCharsets.ISO_8859_1));
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot update launchd.plist for idroid-bt + CarPlay", e);
        }
    }

    private static void patchAllDisabledPlists(File launchdDbDir) {
        if (launchdDbDir == null || !launchdDbDir.isDirectory()) return;
        patchDisabledPlist(new File(launchdDbDir, "disabled.plist"));
        File[] files = launchdDbDir.listFiles();
        if (files == null) return;
        for (File f : files) {
            String name = f.getName();
            if (f.isFile() && name.startsWith("disabled.") && name.endsWith(".plist") && !"disabled.plist".equals(name)) {
                patchDisabledPlist(f);
            }
        }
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
                    for (String dis : DISABLED_DAEMON_LABELS) map.put(dis, Boolean.TRUE);
                    byte[] out = BPlist.write(map);
                    File tmp = new File(disabledFile.getPath() + ".tmp");
                    try (OutputStream os = new FileOutputStream(tmp)) { os.write(out); }
                    tmp.renameTo(disabledFile);
                }
                return;
            }
            String xml = new String(raw, java.nio.charset.StandardCharsets.UTF_8);
            for (String lbl : REENABLED_CARPLAY_LABELS) {
                String q = java.util.regex.Pattern.quote(lbl);
                xml = xml.replaceAll("(?m)^[ \\t]*<key>" + q + "</key>\\s*<(?:true|false)\\s*/>[ \\t]*\\r?\\n?", "");
                xml = xml.replace("<key>" + lbl + "</key><true/>", "");
            }
            for (String dis : DISABLED_DAEMON_LABELS) {
                if (!xml.contains("<key>" + dis + "</key>")) {
                    int end = xml.lastIndexOf("</dict>");
                    if (end > 0) {
                        xml = xml.substring(0, end) + "\t<key>" + dis + "</key>\n\t<true/>\n" + xml.substring(end);
                    }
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

    private static void carplayDisplayPrefs(File root) {
        String plist = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                + "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                + "<plist version=\"1.0\">\n<dict>\n"
                + "\t<key>wirelessdisplay_writeback_pixel_format</key>\n\t<string>BGRA</string>\n"
                + "\t<key>wirelessdisplay_encoder_input_pixel_format</key>\n\t<string>BGRA</string>\n"
                + "\t<key>wirelessdisplay_enable_hw_acc</key>\n\t<false/>\n"
                + "\t<key>allowMetalTransferSession</key>\n\t<false/>\n"
                + "\t<key>allowHardwareTransferSession</key>\n\t<false/>\n"
                + "\t<key>allowSoftwareTransferSession</key>\n\t<true/>\n"
                + "</dict>\n</plist>\n";
        String[] relPaths = {
                "private/var/Managed Preferences/mobile/com.apple.coremedia.plist",
                "private/var/Managed Preferences/root/com.apple.coremedia.plist",
                "private/var/mobile/Library/Preferences/com.apple.coremedia.plist",
                "private/var/root/Library/Preferences/com.apple.coremedia.plist",
        };
        for (String rel : relPaths) {
            File f = new File(root, rel);
            try {
                if (f.exists()) {
                    String cur = new String(readAll(f), java.nio.charset.StandardCharsets.ISO_8859_1);
                    if (cur.contains("wirelessdisplay_writeback_pixel_format")
                            && cur.contains("wirelessdisplay_encoder_input_pixel_format")
                            && cur.contains("<string>BGRA</string>")
                            && cur.contains("allowMetalTransferSession")
                            && cur.contains("wirelessdisplay_enable_hw_acc")) {
                        continue;
                    }
                }
                File parent = f.getParentFile();
                if (parent != null && !parent.isDirectory() && !parent.mkdirs()) continue;
                File fresh = new File(f.getPath() + ".new");
                try (OutputStream out = new FileOutputStream(fresh)) {
                    out.write(plist.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                }
                fresh.setReadable(true, false);
                fresh.renameTo(f);
            } catch (IOException e) {
                Log.w(TAG, "cannot write " + rel, e);
            }
        }
    }

    private static void syncNetworkServices(File root) {
        // Sync both SystemConfiguration preference stores: on some Data roots,
        // /Library/Preferences/SystemConfiguration/preferences.plist is a separate file from
        // /private/var/preferences/SystemConfiguration/preferences.plist, and configd IPMonitor
        // reads ServiceOrder from /Library/Preferences/... first.
        syncOnePreferencesPlist(new File(root, "private/var/preferences/SystemConfiguration/preferences.plist"));
        syncOnePreferencesPlist(new File(root, "Library/Preferences/SystemConfiguration/preferences.plist"));
    }

    @SuppressWarnings("unchecked")
    private static void syncOnePreferencesPlist(File prefs) {
        if (!prefs.isFile()) return;
        try {
            if (android.system.Os.lstat(prefs.getPath()).st_mode != 0
                    && android.system.OsConstants.S_ISLNK(android.system.Os.lstat(prefs.getPath()).st_mode)) {
                return;
            }
        } catch (Throwable ignored) {
        }
        try {
            Object parsed = BPlist.parseAny(readAll(prefs));
            if (!(parsed instanceof java.util.Map)) return;
            java.util.Map<String, Object> doc = (java.util.Map<String, Object>) parsed;
            Object csObj = doc.get("CurrentSet");
            if (!(csObj instanceof String)) return;
            String curSet = (String) csObj;
            if (!curSet.startsWith("/Sets/")) return;
            String setId = curSet.substring("/Sets/".length());
            if (setId.isEmpty()) return;
            Object setsObj = doc.get("Sets");
            if (!(setsObj instanceof java.util.Map)) return;
            Object setObj = ((java.util.Map<String, Object>) setsObj).get(setId);
            if (!(setObj instanceof java.util.Map)) return;
            java.util.Map<String, Object> set = (java.util.Map<String, Object>) setObj;

            boolean changed = false;
            java.util.Map<String, Object> services = (doc.get("NetworkServices") instanceof java.util.Map)
                    ? (java.util.Map<String, Object>) doc.get("NetworkServices") : null;
            if (services == null) {
                services = new java.util.LinkedHashMap<>();
                doc.put("NetworkServices", services);
                changed = true;
            }
            java.util.Map<String, Object> netMap = (set.get("Network") instanceof java.util.Map)
                    ? (java.util.Map<String, Object>) set.get("Network") : null;
            if (netMap == null) {
                netMap = new java.util.LinkedHashMap<>();
                set.put("Network", netMap);
                changed = true;
            }

            // Prune auto-generated duplicate services for en0/en1 so WiFiKit, EthernetSettings,
            // and configd IPMonitor all bind to dev.idroid.en0 and dev.idroid.en1 consistently.
            java.util.List<String> staleIds = new java.util.ArrayList<>();
            for (java.util.Map.Entry<String, Object> ent : services.entrySet()) {
                String k = ent.getKey();
                if ("dev.idroid.en0".equals(k) || "dev.idroid.en1".equals(k)) continue;
                if (ent.getValue() instanceof java.util.Map) {
                    Object ifObj = ((java.util.Map<String, Object>) ent.getValue()).get("Interface");
                    if (ifObj instanceof java.util.Map) {
                        Object dn = ((java.util.Map<String, Object>) ifObj).get("DeviceName");
                        if ("en0".equals(dn) || "en1".equals(dn)) {
                            staleIds.add(k);
                        }
                    }
                }
            }
            if (!staleIds.isEmpty()) {
                java.util.Map<String, Object> setSvc = (netMap.get("Service") instanceof java.util.Map)
                        ? (java.util.Map<String, Object>) netMap.get("Service") : null;
                for (String sid : staleIds) {
                    services.remove(sid);
                    if (setSvc != null) setSvc.remove(sid);
                }
                changed = true;
            }

            changed |= ensureOneNetService(services, netMap, "dev.idroid.en1", "en1", "Ethernet", "Ethernet");
            changed |= ensureOneNetService(services, netMap, "dev.idroid.en0", "en0", "AirPort", "Wi-Fi");

            java.util.Map<String, Object> global = (netMap.get("Global") instanceof java.util.Map)
                    ? (java.util.Map<String, Object>) netMap.get("Global") : null;
            if (global == null) {
                global = new java.util.LinkedHashMap<>();
                netMap.put("Global", global);
                changed = true;
            }
            java.util.Map<String, Object> ipv4 = (global.get("IPv4") instanceof java.util.Map)
                    ? (java.util.Map<String, Object>) global.get("IPv4") : null;
            if (ipv4 == null) {
                ipv4 = new java.util.LinkedHashMap<>();
                global.put("IPv4", ipv4);
                changed = true;
            }
            java.util.List<Object> curOrder = (ipv4.get("ServiceOrder") instanceof java.util.List)
                    ? (java.util.List<Object>) ipv4.get("ServiceOrder")
                    : java.util.Collections.emptyList();
            java.util.List<Object> newOrder = new java.util.ArrayList<>(curOrder.size() + 2);
            newOrder.add("dev.idroid.en1");
            newOrder.add("dev.idroid.en0");
            for (Object item : curOrder) {
                if ("dev.idroid.en1".equals(item) || "dev.idroid.en0".equals(item)) continue;
                if (item instanceof String && staleIds.contains((String) item)) continue;
                newOrder.add(item);
            }
            if (!newOrder.equals(curOrder)) {
                ipv4.put("ServiceOrder", newOrder);
                changed = true;
            }
            if (!changed) return;
            byte[] out = BPlist.write(doc);
            File tmp = new File(prefs.getPath() + ".new");
            try (OutputStream os = new FileOutputStream(tmp)) { os.write(out); }
            tmp.setReadable(true, false);
            if (!tmp.renameTo(prefs)) throw new IOException("cannot replace preferences.plist");
        } catch (Throwable t) {
            Log.w(TAG, "cannot sync en1/en0 network services in preferences.plist", t);
        }
    }

    @SuppressWarnings("unchecked")
    private static boolean ensureOneNetService(java.util.Map<String, Object> services,
                                               java.util.Map<String, Object> netMap,
                                               String svcId, String devName, String hw, String userLabel) {
        boolean changed = false;
        java.util.Map<String, Object> svc = (services.get(svcId) instanceof java.util.Map)
                ? (java.util.Map<String, Object>) services.get(svcId) : null;
        if (svc == null) {
            svc = new java.util.LinkedHashMap<>();
            services.put(svcId, svc);
            changed = true;
        }
        java.util.Map<String, Object> iface = (svc.get("Interface") instanceof java.util.Map)
                ? (java.util.Map<String, Object>) svc.get("Interface") : null;
        if (iface == null) {
            iface = new java.util.LinkedHashMap<>();
            svc.put("Interface", iface);
            changed = true;
        }
        if (!devName.equals(iface.get("DeviceName"))) { iface.put("DeviceName", devName); changed = true; }
        if (!hw.equals(iface.get("Hardware"))) { iface.put("Hardware", hw); changed = true; }
        if (!"Ethernet".equals(iface.get("Type"))) { iface.put("Type", "Ethernet"); changed = true; }
        if (!svc.containsKey("UserDefinedName")) { svc.put("UserDefinedName", userLabel); changed = true; }
        if (!iface.containsKey("UserDefinedName")) { iface.put("UserDefinedName", userLabel); changed = true; }

        if (!(svc.get("DNS") instanceof java.util.Map)) {
            svc.put("DNS", new java.util.LinkedHashMap<String, Object>());
            changed = true;
        }
        java.util.Map<String, Object> ipv4Proto = (svc.get("IPv4") instanceof java.util.Map)
                ? (java.util.Map<String, Object>) svc.get("IPv4") : null;
        if (ipv4Proto == null) {
            ipv4Proto = new java.util.LinkedHashMap<>();
            svc.put("IPv4", ipv4Proto);
            changed = true;
        }
        if (!"DHCP".equals(ipv4Proto.get("ConfigMethod"))) {
            ipv4Proto.put("ConfigMethod", "DHCP");
            changed = true;
        }
        java.util.Map<String, Object> ipv6Proto = (svc.get("IPv6") instanceof java.util.Map)
                ? (java.util.Map<String, Object>) svc.get("IPv6") : null;
        if (ipv6Proto == null) {
            ipv6Proto = new java.util.LinkedHashMap<>();
            ipv6Proto.put("ConfigMethod", "Automatic");
            svc.put("IPv6", ipv6Proto);
            changed = true;
        }
        if (!(svc.get("Proxies") instanceof java.util.Map)) {
            java.util.Map<String, Object> proxies = new java.util.LinkedHashMap<>();
            proxies.put("ExceptionsList", new java.util.ArrayList<Object>(Arrays.asList("*.local", "169.254/16")));
            proxies.put("FTPPassive", Integer.valueOf(1));
            svc.put("Proxies", proxies);
            changed = true;
        }

        java.util.Map<String, Object> setSvc = (netMap.get("Service") instanceof java.util.Map)
                ? (java.util.Map<String, Object>) netMap.get("Service") : null;
        if (setSvc == null) {
            setSvc = new java.util.LinkedHashMap<>();
            netMap.put("Service", setSvc);
            changed = true;
        }
        String linkPath = "/NetworkServices/" + svcId;
        Object existingLink = setSvc.get(svcId);
        boolean linkOk = (existingLink instanceof java.util.Map)
                && linkPath.equals(((java.util.Map<String, Object>) existingLink).get("__LINK__"));
        if (!linkOk) {
            java.util.Map<String, Object> wantLink = new java.util.LinkedHashMap<>();
            wantLink.put("__LINK__", linkPath);
            setSvc.put(svcId, wantLink);
            changed = true;
        }
        return changed;
    }

    @SuppressWarnings("unchecked")
    private static void enableWifi5GhzAutoJoin(File root) {
        File f = new File(root, "private/var/preferences/SystemConfiguration/com.apple.wifi.plist");
        if (!f.isFile()) return;
        try {
            byte[] raw = readAll(f);
            Object parsed = BPlist.parseAny(raw);
            if (!(parsed instanceof java.util.Map)) return;
            java.util.Map<String, Object> map = (java.util.Map<String, Object>) parsed;
            if (Boolean.TRUE.equals(map.get("Enable5GhzAutoJoinScan"))) return;
            map.put("Enable5GhzAutoJoinScan", Boolean.TRUE);
            byte[] out = BPlist.write(map);
            File tmp = new File(f.getPath() + ".new");
            try (OutputStream os = new FileOutputStream(tmp)) { os.write(out); }
            tmp.setReadable(true, false);
            tmp.renameTo(f);
        } catch (Throwable t) {
            Log.w(TAG, "cannot update Enable5GhzAutoJoinScan in com.apple.wifi.plist", t);
        }
    }

    private static void transcodeCarPlayWallpapers(File root) {
        File stamp = new File(root, "private/var/mobile/Library/Caches/.idroid_carplay_heic_v1");
        if (stamp.exists()) return;
        String[] dirs = {
                "System/Library/PrivateFrameworks/CarPlayUIServices.framework",
                "System/Library/CoreServices/CarPlay.app",
                "Applications/CarPlaySettings.app",
                "Applications/CarPlayWallpaper.app"
        };
        int converted = 0;
        for (String rel : dirs) {
            File dir = new File(root, rel);
            File[] files = dir.listFiles();
            if (files == null) continue;
            for (File f : files) {
                if (!f.isFile() || !f.getName().endsWith(".heic")) continue;
                try {
                    File orig = new File(dir, f.getName() + ".orig");
                    if (!orig.isFile()) {
                        byte[] raw = readAll(f);
                        if (raw.length > 4 && ((raw[0] == (byte) 0xFF && raw[1] == (byte) 0xD8)
                                || (raw[0] == (byte) 0x89 && raw[1] == (byte) 0x50))) {
                            continue;
                        }
                        try (OutputStream os = new FileOutputStream(orig)) { os.write(raw); }
                        orig.setReadable(true, false);
                    }
                    android.graphics.BitmapFactory.Options opts = new android.graphics.BitmapFactory.Options();
                    opts.inPreferredConfig = android.graphics.Bitmap.Config.ARGB_8888;
                    android.graphics.Bitmap bmp = android.graphics.BitmapFactory.decodeFile(orig.getPath(), opts);
                    if (bmp == null) continue;
                    File tmp = new File(dir, f.getName() + ".tmp");
                    try (OutputStream os = new FileOutputStream(tmp)) {
                        bmp.compress(android.graphics.Bitmap.CompressFormat.JPEG, 96, os);
                    } finally {
                        bmp.recycle();
                    }
                    if (tmp.length() > 1024) {
                        tmp.setReadable(true, false);
                        if (!tmp.renameTo(f)) {
                            byte[] jbytes = readAll(tmp);
                            try (OutputStream os = new FileOutputStream(f)) { os.write(jbytes); }
                            f.setReadable(true, false);
                            tmp.delete();
                        }
                        converted++;
                    } else {
                        tmp.delete();
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "Failed transcoding CarPlay HEIC " + f.getName(), t);
                }
            }
        }
        try {
            File parent = stamp.getParentFile();
            if (parent != null && !parent.isDirectory()) parent.mkdirs();
            try (OutputStream os = new FileOutputStream(stamp)) {
                os.write(("converted=" + converted + "\n").getBytes(java.nio.charset.StandardCharsets.UTF_8));
            }
        } catch (Exception e) {
            Log.w(TAG, "cannot write CarPlay HEIC stamp", e);
        }
    }

    @SuppressWarnings("unchecked")
    private static void flushBlackCarPlayWallpaperCache(File root) {
        File stamp = new File(root, "private/var/mobile/Library/Caches/.idroid_carplay_wp_flushed_v4");
        if (stamp.exists()) return;
        try {
            deleteTreeContents(new File(root, "private/var/mobile/Library/Caches/MappedImageCache"));
            deleteTreeContents(new File(root, "private/var/mobile/Library/Caches/com.apple.CarPlayApp"));
            deleteTreeContents(new File(root, "private/var/mobile/Library/Caches/com.apple.CarPlayWallpaper"));
            new File(root, "private/var/mobile/Library/Preferences/com.apple.CarPlayWallpaper.plist").delete();

            File appsDir = new File(root, "private/var/mobile/Containers/Data/Application");
            File[] containers = appsDir.listFiles(File::isDirectory);
            if (containers != null) {
                for (File dir : containers) {
                    File meta = new File(dir, ".com.apple.mobile_container_manager.metadata.plist");
                    if (!meta.isFile()) continue;
                    String raw = new String(readAll(meta), java.nio.charset.StandardCharsets.ISO_8859_1);
                    if (raw.contains("com.apple.CarPlayWallpaper") || raw.contains("com.apple.CarPlayApp")) {
                        deleteTreeContents(new File(dir, "Library/Caches/MappedImageCache"));
                        deleteTreeContents(new File(dir, "Library/Caches/com.apple.CarPlayWallpaper"));
                        deleteTreeContents(new File(dir, "Library/Caches/com.apple.CarPlayApp"));
                        new File(dir, "Library/Preferences/com.apple.CarPlayWallpaper.plist").delete();
                    }
                }
            }

            File cpPref = new File(root, "private/var/mobile/Library/Preferences/com.apple.CarPlayApp.plist");
            if (cpPref.isFile()) {
                byte[] bytes = readAll(cpPref);
                if (BPlist.isBinaryPlist(bytes)) {
                    Object parsed = BPlist.parse(bytes);
                    if (parsed instanceof java.util.Map) {
                        java.util.Map<String, Object> map = (java.util.Map<String, Object>) parsed;
                        if (map.remove("CARWallpaperCacheVersionKey") != null) {
                            byte[] updated = BPlist.write(map);
                            File tmp = new File(cpPref.getPath() + ".new");
                            try (OutputStream os = new FileOutputStream(tmp)) { os.write(updated); }
                            tmp.setReadable(true, false);
                            tmp.renameTo(cpPref);
                        }
                    }
                }
            }

            File parent = stamp.getParentFile();
            if (parent != null && !parent.isDirectory()) parent.mkdirs();
            try (OutputStream os = new FileOutputStream(stamp)) {
                os.write("v4\n".getBytes(java.nio.charset.StandardCharsets.UTF_8));
            }
        } catch (Exception e) {
            Log.w(TAG, "cannot flush CarPlay wallpaper cache", e);
        }
    }

    private static void deleteTreeContents(File dir) {
        if (dir == null || !dir.exists()) return;
        File[] children = dir.listFiles();
        if (children != null) {
            for (File c : children) {
                if (c.isDirectory()) deleteTreeContents(c);
                c.delete();
            }
        }
    }

    private static int installDataAssets(Context c, String prefix, File to) {
        try {
            return BundleAssets.install(
                    new File(c.getApplicationInfo().sourceDir), prefix, to, false, GuestFiles::chmod);
        } catch (IOException e) {
            Log.w(TAG, "cannot install " + prefix, e);
            return 0;
        }
    }

    /** Applies exact POSIX permissions (e.g. 0755 or 0644), propagating errors as IOException. */
    static void chmod(File f, int mode) throws IOException {
        try {
            android.system.Os.chmod(f.getPath(), mode);
        } catch (android.system.ErrnoException e) {
            throw new IOException("chmod " + Integer.toOctalString(mode) + " " + f, e);
        }
    }

    /**
     * The package's files under `prefix` into `to`, where they differ; none: nothing.
     * Returns how many files the package has there (0 also when it cannot be read).
     */
    static int copy(Context c, String prefix, File to) {
        try {
            return BundleAssets.install(
                    new File(c.getApplicationInfo().sourceDir), prefix, to, true, GuestFiles::chmod);
        } catch (IOException e) {
            Log.w(TAG, "cannot install " + prefix, e);
            return 0;
        }
    }

    // An APK built without the iOS SDK has no bundled files to update.
    static boolean differs(Context c, String prefix, File installed) throws IOException {
        try (ZipFile apk = new ZipFile(c.getApplicationInfo().sourceDir)) {
            for (Enumeration<? extends ZipEntry> all = apk.entries(); all.hasMoreElements(); ) {
                ZipEntry e = all.nextElement();
                if (e.isDirectory() || !e.getName().startsWith(prefix)) continue;
                File file = new File(installed, e.getName().substring(prefix.length()));
                if (!file.isFile() || file.length() != e.getSize()) return true;
                try (InputStream in = apk.getInputStream(e)) {
                    if (!Arrays.equals(readAll(in), readAll(file))) return true;
                }
            }
        }
        return false;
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
