// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.os.Parcel;
import android.os.RemoteException;
import android.system.Os;
import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.UUID;

/**
 * UID-0 ConfigFS + FunctionFS handler plugged into {@link PrivilegeRootServer}.
 *
 * <p>Follows CarVeX's {@code orig.*} snapshot + {@code restore.sh} + {@code watchdog.sh}
 * rollback pattern so exiting or crashing the app always restores Android's original USB gadget,
 * UDC binding, and Type-C/USB role nodes.
 */
final class UsbBridgeRootHandler implements PrivilegeRootServer.ExtensionHandler {
    private static final String TAG = "iDroidUsbRoot";

    private static final class ActiveSession {
        final String mode;
        final String token;
        final String dir;
        final String mount;
        final String ffsFn;
        final String ncmFn;
        final String gadget;
        final String config;
        final String controller;

        ActiveSession(String mode, String token, String dir, String mount, String ffsFn,
                      String ncmFn, String gadget, String config, String controller) {
            this.mode = mode;
            this.token = token;
            this.dir = dir;
            this.mount = mount;
            this.ffsFn = ffsFn;
            this.ncmFn = ncmFn;
            this.gadget = gadget;
            this.config = config;
            this.controller = controller;
        }
    }

    private final Object lock = new Object();
    private volatile ActiveSession session;

    @Override
    public boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        switch (code) {
            case PrivilegeRootServer.CODE_USB_ENABLE: {
                data.enforceInterface(PrivilegeRootServer.DESCRIPTOR);
                String mode = data.readString();
                String apkPath = data.readString();
                int ownerPid = data.readInt();
                String res = enable(mode, apkPath, ownerPid);
                if (reply != null) {
                    reply.writeNoException();
                    reply.writeString(res);
                }
                return true;
            }
            case PrivilegeRootServer.CODE_USB_DISABLE: {
                data.enforceInterface(PrivilegeRootServer.DESCRIPTOR);
                String res = disable();
                if (reply != null) {
                    reply.writeNoException();
                    reply.writeString(res);
                }
                return true;
            }
            case PrivilegeRootServer.CODE_USB_ROLE_NCM: {
                data.enforceInterface(PrivilegeRootServer.DESCRIPTOR);
                String res = switchRoleToHost();
                if (reply != null) {
                    reply.writeNoException();
                    reply.writeString(res);
                }
                return true;
            }
            case PrivilegeRootServer.CODE_USB_STATUS: {
                data.enforceInterface(PrivilegeRootServer.DESCRIPTOR);
                String res = status();
                if (reply != null) {
                    reply.writeNoException();
                    reply.writeString(res);
                }
                return true;
            }
            default:
                return false;
        }
    }

    @Override
    public void onCleanup() {
        disable();
    }

    private String enable(String mode, String apkPath, int ownerPid) {
        if (Os.getuid() != 0) {
            return "ERR:requires_root:uid=" + Os.getuid();
        }
        String cleanMode = UsbFunctionFsDescriptors.MODE_CARPLAY_IAP2.equals(mode)
                ? UsbFunctionFsDescriptors.MODE_CARPLAY_IAP2
                : UsbFunctionFsDescriptors.MODE_USBMUX;
        if (apkPath == null || apkPath.isEmpty() || !new File(apkPath).isFile()) {
            return "ERR:invalid_apk_path";
        }
        if (ownerPid <= 0) {
            return "ERR:invalid_owner_pid";
        }

        synchronized (lock) {
            if (session != null) {
                disableLocked();
            }
            try {
                String discover = runSh(DISCOVER_GADGET_SCRIPT).trim();
                String[] parts = discover.split("\t");
                if (parts.length != 3) {
                    return "ERR:gadget_not_found:" + discover;
                }
                String gadget = parts[0];
                String config = parts[1];
                String controller = parts[2];

                String tok = UUID.randomUUID().toString().replace("-", "").substring(0, 8);
                String dir = "/data/local/tmp/idroid-usb-" + tok;
                boolean includeNcm = UsbFunctionFsDescriptors.MODE_CARPLAY_IAP2.equals(cleanMode);
                String name = includeNcm ? ("idroid" + tok) : ("id3" + tok);
                String mount = "/dev/usb-ffs/" + name;
                String ffsFn = gadget + "/functions/ffs." + name;
                String ncmFn = gadget + "/functions/ncm.id" + tok;
                String apkQuoted = "'" + apkPath.replace("'", "'\\''") + "'";

                String setupScript = buildSetupScript(
                        cleanMode, includeNcm, gadget, config, controller, tok,
                        dir, name, mount, ffsFn, ncmFn, apkQuoted, ownerPid);
                String out = runSh(setupScript);
                if (!out.contains("OK")) {
                    Log.w(TAG, "USB bridge setup failed: " + out);
                    return "ERR:setup_failed:" + out.trim();
                }

                session = new ActiveSession(cleanMode, tok, dir, mount, ffsFn, ncmFn, gadget, config, controller);
                Log.i(TAG, "USB bridge active: mode=" + cleanMode + " mount=" + mount + " udc=" + controller);
                return "OK:" + cleanMode + ":" + dir + ":" + mount;
            } catch (Throwable t) {
                Log.e(TAG, "USB bridge enable error", t);
                return "ERR:" + t.getClass().getSimpleName() + ":" + t.getMessage();
            }
        }
    }

    private String disable() {
        synchronized (lock) {
            return disableLocked();
        }
    }

    private String disableLocked() {
        ActiveSession s = session;
        session = null;
        if (s == null) return "OK:already_stopped";
        try {
            String restoreScript = "if test -f '" + s.dir + "/restore.sh'; then "
                    + "/system/bin/sh '" + s.dir + "/restore.sh' 2>/dev/null || true; fi; "
                    + "rm -rf '" + s.dir + "' 2>/dev/null || true; printf 'OK:restored\\n'";
            String out = runSh(restoreScript).trim();
            Log.i(TAG, "USB bridge restored original Android gadget (" + s.dir + ")");
            return out.isEmpty() ? "OK:restored" : out;
        } catch (Throwable t) {
            Log.w(TAG, "USB bridge restore error", t);
            return "ERR:restore:" + t.getMessage();
        }
    }

    private String switchRoleToHost() {
        if (Os.getuid() != 0) return "ERR:requires_root";
        ActiveSession s = session;
        if (s == null) return "ERR:not_active";
        // Per CarVeX / 24A446 flip sequence: drop UDC first, wait ~450ms for bus detach,
        // then switch usb_role / typec data_role / otg_mode to host.
        String script = "if test -f '" + s.dir + "/worker.pid'; then kill -TERM \"$(cat '" + s.dir + "/worker.pid')\" 2>/dev/null || true; fi\n"
                + "printf '\\n' >'" + s.gadget + "/UDC' 2>/dev/null || true\n"
                + "rm -f '" + s.config + "/f0.id'* '" + s.config + "/f9.id'* 2>/dev/null || true\n"
                + "umount '" + s.mount + "' 2>/dev/null || true\n"
                + "rmdir '" + s.mount + "' 2>/dev/null || true\n"
                + "rmdir '" + s.ffsFn + "' 2>/dev/null || true\n"
                + "rmdir '" + s.ncmFn + "' 2>/dev/null || true\n"
                + "sleep 0.45\n"
                + "switched=0\n"
                + "for rs in /sys/class/usb_role/*/role; do\n"
                + "  test -w \"$rs\" || continue\n"
                + "  (printf 'host\\n' >\"$rs\" 2>/dev/null || printf 'host' >\"$rs\" 2>/dev/null) && printf 'USB_ROLE:%s\\n' \"$rs\" && switched=1\n"
                + "done\n"
                + "for port in /sys/class/typec/port*; do\n"
                + "  test -w \"$port/data_role\" || continue\n"
                + "  (printf 'host\\n' >\"$port/data_role\" 2>/dev/null || printf 'host' >\"$port/data_role\" 2>/dev/null) && printf 'TYPEC_ROLE:%s\\n' \"$port\" && switched=1\n"
                + "done\n"
                + "for otg in /sys/devices/platform/*/otg_mode /sys/devices/platform/*/*/otg_mode /sys/class/dual_role_usb/*/mode; do\n"
                + "  test -w \"$otg\" || continue\n"
                + "  (printf 'host\\n' >\"$otg\" 2>/dev/null || printf 'host' >\"$otg\" 2>/dev/null) && printf 'OTG_ROLE:%s\\n' \"$otg\" && switched=1\n"
                + "done\n"
                + "test \"$switched\" = 1 && printf 'SWITCH_OK\\n' || printf 'SWITCH_UNAVAILABLE\\n'\n";
        try {
            return runSh(script).trim();
        } catch (Throwable t) {
            return "ERR:role_switch:" + t.getMessage();
        }
    }

    private String status() {
        ActiveSession s = session;
        if (s == null) {
            return "INACTIVE";
        }
        boolean enabled = new File(s.dir, "ffs.enabled").exists();
        boolean workerReady = new File(s.dir, "worker.ready").exists();
        String roleReq = readTrimmed(new File(s.dir, "role.request"));
        String relayState = readTrimmed(new File(s.dir, "relay.state"));
        String ncmIf = "";
        if (UsbFunctionFsDescriptors.MODE_CARPLAY_IAP2.equals(s.mode)) {
            ncmIf = readTrimmed(new File(s.ncmFn, "ifname"));
            if (ncmIf.startsWith("(") || ncmIf.contains("unnamed")) ncmIf = "";
        }
        return "ACTIVE:" + s.mode + ":ready=" + workerReady + ":enabled=" + enabled
                + ":dir=" + s.dir + ":mount=" + s.mount
                + (relayState.isEmpty() ? "" : ":relay=" + relayState)
                + (ncmIf.isEmpty() ? "" : ":ncm=" + ncmIf)
                + (roleReq.isEmpty() ? "" : ":role=" + roleReq);
    }

    private static String readTrimmed(File f) {
        if (!f.isFile()) return "";
        try {
            return new String(Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8).trim();
        } catch (Throwable ignored) {
            return "";
        }
    }

    private static String buildSetupScript(
            String mode,
            boolean includeNcm,
            String gadget,
            String config,
            String controller,
            String tok,
            String dir,
            String name,
            String mount,
            String ffsFn,
            String ncmFn,
            String apkPathQuoted,
            int ownerPid) {
        StringBuilder sb = new StringBuilder();
        sb.append("mkdir -m 700 ").append(dir).append(" || exit 61\n");
        sb.append("cat ").append(gadget).append("/idVendor >").append(dir).append("/orig.vid 2>/dev/null || true\n");
        sb.append("cat ").append(gadget).append("/idProduct >").append(dir).append("/orig.pid 2>/dev/null || true\n");
        sb.append("cat ").append(gadget).append("/bDeviceClass >").append(dir).append("/orig.class 2>/dev/null || true\n");
        sb.append("cat ").append(gadget).append("/bDeviceSubClass >").append(dir).append("/orig.subclass 2>/dev/null || true\n");
        sb.append("cat ").append(gadget).append("/bDeviceProtocol >").append(dir).append("/orig.protocol 2>/dev/null || true\n");
        sb.append("getprop sys.usb.config >").append(dir).append("/orig.syscfg 2>/dev/null || true\n");
        sb.append("if test -d ").append(gadget).append("/strings/0x409; then\n");
        sb.append("  cat ").append(gadget).append("/strings/0x409/manufacturer >").append(dir).append("/orig.mfg 2>/dev/null || true\n");
        sb.append("  cat ").append(gadget).append("/strings/0x409/product >").append(dir).append("/orig.prod 2>/dev/null || true\n");
        sb.append("  cat ").append(gadget).append("/strings/0x409/serialnumber >").append(dir).append("/orig.serial 2>/dev/null || true\n");
        sb.append("fi\n");
        sb.append(": >").append(dir).append("/orig.roles\n");
        sb.append("for rnode in /sys/class/usb_role/*/role /sys/class/typec/port*/data_role /sys/class/dual_role_usb/*/mode; do\n");
        sb.append("  test -r \"$rnode\" || continue\n");
        sb.append("  rval=\"$(cat \"$rnode\" 2>/dev/null | sed -E 's/.*\\[([a-zA-Z0-9_-]+)\\].*/\\1/' | tr -d '\\r\\n')\"\n");
        sb.append("  test -n \"$rval\" && printf '%s\\t%s\\n' \"$rnode\" \"$rval\" >>").append(dir).append("/orig.roles\n");
        sb.append("done\n");
        sb.append(": >").append(dir).append("/orig.bindings\n");
        sb.append("for f in ").append(config).append("/*; do\n");
        sb.append("  if test -L \"$f\"; then\n");
        sb.append("    bname=\"$(basename \"$f\")\"\n");
        sb.append("    case \"$bname\" in f0.id*|f9.id*) continue;; esac\n");
        sb.append("    printf '%s\\t%s\\n' \"$bname\" \"$(readlink -f \"$f\")\" >>").append(dir).append("/orig.bindings\n");
        sb.append("  fi\n");
        sb.append("done\n");

        // Write rollback script restoring roles, descriptors, strings, bindings, and UDC.
        String name1 = "id1" + tok;
        String name2 = "id2" + tok;
        String mount1 = "/dev/usb-ffs/" + name1;
        String mount2 = "/dev/usb-ffs/" + name2;
        String ffsFn1 = gadget + "/functions/ffs." + name1;
        String ffsFn2 = gadget + "/functions/ffs." + name2;

        sb.append("cat >").append(dir).append("/restore.sh <<IDROID_USB_RESTORE\n");
        sb.append("for pf in '").append(dir).append("/worker.pid' '").append(dir).append("/worker1.pid' '").append(dir).append("/worker2.pid'; do\n");
        sb.append("  if test -f \"\\$pf\"; then kill -TERM \"\\$(cat \"\\$pf\")\" 2>/dev/null || true; fi\n");
        sb.append("done\n");
        sb.append("if test -s '").append(dir).append("/orig.roles'; then\n");
        sb.append("  while IFS=\"\\$(printf '\\t')\" read -r rnode rval; do\n");
        sb.append("    if test -n \"\\$rnode\" && test -w \"\\$rnode\"; then\n");
        sb.append("      target_role=\"\\$rval\"\n");
        sb.append("      test \"\\$target_role\" = \"host\" && target_role=\"device\"\n");
        sb.append("      printf '%s\\n' \"\\$target_role\" >\"\\$rnode\" 2>/dev/null || printf '%s' \"\\$target_role\" >\"\\$rnode\" 2>/dev/null || true\n");
        sb.append("    fi\n");
        sb.append("  done <'").append(dir).append("/orig.roles'\n");
        sb.append("fi\n");
        sb.append("printf '\\n' >'").append(gadget).append("/UDC' 2>/dev/null || true\n");
        sb.append("for cf in '").append(config).append("'/*; do test -L \"\\$cf\" && rm -f \"\\$cf\" 2>/dev/null || true; done\n");
        sb.append("for ec in b.2 b.3 b.4; do\n");
        sb.append("  if test -d '").append(gadget).append("/configs/'\"\\$ec\"; then\n");
        sb.append("    for cf in '").append(gadget).append("/configs/'\"\\$ec\"/*; do test -L \"\\$cf\" && rm -f \"\\$cf\" 2>/dev/null || true; done\n");
        sb.append("    rmdir '").append(gadget).append("/configs/'\"\\$ec\"/strings/0x409 2>/dev/null || true\n");
        sb.append("    rmdir '").append(gadget).append("/configs/'\"\\$ec\" 2>/dev/null || true\n");
        sb.append("  fi\n");
        sb.append("done\n");
        sb.append("umount '").append(mount).append("' 2>/dev/null || true\n");
        sb.append("rmdir '").append(mount).append("' 2>/dev/null || true\n");
        sb.append("rmdir '").append(ffsFn).append("' 2>/dev/null || true\n");
        if (!includeNcm) {
            sb.append("umount '").append(mount1).append("' 2>/dev/null || true\n");
            sb.append("rmdir '").append(mount1).append("' 2>/dev/null || true\n");
            sb.append("rmdir '").append(ffsFn1).append("' 2>/dev/null || true\n");
            sb.append("umount '").append(mount2).append("' 2>/dev/null || true\n");
            sb.append("rmdir '").append(mount2).append("' 2>/dev/null || true\n");
            sb.append("rmdir '").append(ffsFn2).append("' 2>/dev/null || true\n");
        }
        sb.append("rmdir '").append(ncmFn).append("' 2>/dev/null || true\n");
        sb.append("if test -s '").append(dir).append("/orig.vid'; then cat '").append(dir).append("/orig.vid' >'").append(gadget).append("/idVendor' 2>/dev/null || true; fi\n");
        sb.append("if test -s '").append(dir).append("/orig.pid'; then cat '").append(dir).append("/orig.pid' >'").append(gadget).append("/idProduct' 2>/dev/null || true; fi\n");
        sb.append("if test -s '").append(dir).append("/orig.class'; then cat '").append(dir).append("/orig.class' >'").append(gadget).append("/bDeviceClass' 2>/dev/null || true; fi\n");
        sb.append("if test -s '").append(dir).append("/orig.subclass'; then cat '").append(dir).append("/orig.subclass' >'").append(gadget).append("/bDeviceSubClass' 2>/dev/null || true; fi\n");
        sb.append("if test -s '").append(dir).append("/orig.protocol'; then cat '").append(dir).append("/orig.protocol' >'").append(gadget).append("/bDeviceProtocol' 2>/dev/null || true; fi\n");
        sb.append("if test -d '").append(gadget).append("/strings/0x409'; then\n");
        sb.append("  if test -s '").append(dir).append("/orig.mfg'; then cat '").append(dir).append("/orig.mfg' >'").append(gadget).append("/strings/0x409/manufacturer' 2>/dev/null || true; fi\n");
        sb.append("  if test -s '").append(dir).append("/orig.prod'; then cat '").append(dir).append("/orig.prod' >'").append(gadget).append("/strings/0x409/product' 2>/dev/null || true; fi\n");
        sb.append("  if test -s '").append(dir).append("/orig.serial'; then cat '").append(dir).append("/orig.serial' >'").append(gadget).append("/strings/0x409/serialnumber' 2>/dev/null || true; fi\n");
        sb.append("fi\n");
        sb.append("if test -s '").append(dir).append("/orig.bindings'; then\n");
        sb.append("  while IFS=\"\\$(printf '\\t')\" read -r lname ltarget; do\n");
        sb.append("    if test -n \"\\$lname\" && test -d \"\\$ltarget\"; then\n");
        sb.append("      rm -f '").append(config).append("'\"/\\$lname\" 2>/dev/null || true\n");
        sb.append("      ln -s \"\\$ltarget\" '").append(config).append("'\"/\\$lname\" 2>/dev/null || true\n");
        sb.append("    fi\n");
        sb.append("  done <'").append(dir).append("/orig.bindings'\n");
        sb.append("  for w in \\$(seq 1 20); do\n");
        sb.append("    test \"\\$(cat '").append(gadget).append("/UDC' 2>/dev/null)\" = '").append(controller).append("' && break\n");
        sb.append("    printf '%s' '").append(controller).append("' >'").append(gadget).append("/UDC' 2>/dev/null && break\n");
        sb.append("    sleep 0.05\n");
        sb.append("  done\n");
        sb.append("fi\n");
        sb.append("IDROID_USB_RESTORE\n");

        // Owner-death watchdog automatically runs restore.sh if app dies abruptly.
        sb.append("owner_start=\"$(awk '{print $22}' /proc/").append(ownerPid).append("/stat 2>/dev/null)\"\n");
        sb.append("test -n \"$owner_start\" || exit 61\n");
        sb.append("cat >").append(dir).append("/watchdog.sh <<'IDROID_USB_WATCH'\n");
        sb.append("watch_pid=\"$1\"\n");
        sb.append("watch_start=\"$2\"\n");
        sb.append("watch_dir=\"$3\"\n");
        sb.append("while test -d \"/proc/$watch_pid\" && test \"$(awk '{print $22}' \"/proc/$watch_pid/stat\" 2>/dev/null)\" = \"$watch_start\" && test -d \"$watch_dir\"; do\n");
        sb.append("  sleep 1\n");
        sb.append("done\n");
        sb.append("if test -f \"$watch_dir/restore.sh\"; then\n");
        sb.append("  /system/bin/sh \"$watch_dir/restore.sh\" 2>/dev/null || true\n");
        sb.append("  rm -rf \"$watch_dir\" 2>/dev/null || true\n");
        sb.append("fi\n");
        sb.append("IDROID_USB_WATCH\n");
        sb.append("/system/bin/sh ").append(dir).append("/watchdog.sh \"").append(ownerPid).append("\" \"$owner_start\" \"").append(dir).append("\" </dev/null >/dev/null 2>&1 &\n");

        // Detach UDC cleanly before mounting FunctionFS and spawning EP0 worker.
        sb.append("printf '\\n' >").append(gadget).append("/UDC 2>/dev/null || true\n");
        sb.append("mkdir ").append(ffsFn).append(" || exit 62\n");
        sb.append("mkdir -p ").append(mount).append(" || exit 63\n");
        sb.append("mount -t functionfs ").append(name).append(" ").append(mount).append(" || exit 64\n");
        sb.append("for ffs_wait in $(seq 1 25); do test -e ").append(mount).append("/ep0 && break; sleep 0.02; done\n");
        sb.append("test -e ").append(mount).append("/ep0 || exit 64\n");
        sb.append("CLASSPATH=").append(apkPathQuoted).append(" /system/bin/app_process /system/bin --nice-name=idroid-usb-").append(tok)
                .append(" dev.idroid.panel.UsbBridgeFunctionFsMain ")
                .append(mode).append(" ").append(mount).append(" ").append(dir).append(" ")
                .append(ownerPid).append(" \"$owner_start\" </dev/null >").append(dir).append("/worker.log 2>&1 &\n");
        sb.append("wp=$!\n");
        sb.append("echo \"$wp\" >").append(dir).append("/worker.pid\n");
        sb.append("for i in $(seq 1 50); do\n");
        sb.append("  test -f ").append(dir).append("/worker.ready && break\n");
        sb.append("  kill -0 \"$wp\" 2>/dev/null || break\n");
        sb.append("  sleep 0.05\n");
        sb.append("done\n");
        sb.append("if test ! -f ").append(dir).append("/worker.ready; then\n");
        sb.append("  cat ").append(dir).append("/worker.log 2>/dev/null || true\n");
        sb.append("  /system/bin/sh ").append(dir).append("/restore.sh 2>/dev/null || true\n");
        sb.append("  rm -rf ").append(dir).append(" 2>/dev/null || true\n");
        sb.append("  exit 65\n");
        sb.append("fi\n");

        if (!includeNcm) {
            // Create independent minimal placeholder FunctionFS instances for b.1 and b.2
            // so Windows does not fail with ProblemCode=10 (shared ffs) and Linux does not reject empty configs (-22).
            sb.append("mkdir -p ").append(dir).append("/id1 ").append(dir).append("/id2 || exit 61\n");
            sb.append("mkdir ").append(ffsFn1).append(" || exit 62\n");
            sb.append("mkdir -p ").append(mount1).append(" || exit 63\n");
            sb.append("mount -t functionfs ").append(name1).append(" ").append(mount1).append(" || exit 64\n");
            sb.append("for ffs_wait in $(seq 1 25); do test -e ").append(mount1).append("/ep0 && break; sleep 0.02; done\n");
            sb.append("test -e ").append(mount1).append("/ep0 || exit 64\n");
            sb.append("CLASSPATH=").append(apkPathQuoted).append(" /system/bin/app_process /system/bin --nice-name=idroid-usb1-").append(tok)
                    .append(" dev.idroid.panel.UsbBridgeFunctionFsMain ")
                    .append(UsbFunctionFsDescriptors.MODE_PLACEHOLDER).append(" ").append(mount1).append(" ").append(dir).append("/id1 ")
                    .append(ownerPid).append(" \"$owner_start\" </dev/null >").append(dir).append("/worker1.log 2>&1 &\n");
            sb.append("wp1=$!\n");
            sb.append("echo \"$wp1\" >").append(dir).append("/worker1.pid\n");
            sb.append("for i in $(seq 1 50); do\n");
            sb.append("  test -f ").append(dir).append("/id1/worker.ready && break\n");
            sb.append("  kill -0 \"$wp1\" 2>/dev/null || break\n");
            sb.append("  sleep 0.05\n");
            sb.append("done\n");
            sb.append("if test ! -f ").append(dir).append("/id1/worker.ready; then\n");
            sb.append("  cat ").append(dir).append("/worker1.log 2>/dev/null || true\n");
            sb.append("  /system/bin/sh ").append(dir).append("/restore.sh 2>/dev/null || true\n");
            sb.append("  rm -rf ").append(dir).append(" 2>/dev/null || true\n");
            sb.append("  exit 65\n");
            sb.append("fi\n");

            sb.append("mkdir ").append(ffsFn2).append(" || exit 62\n");
            sb.append("mkdir -p ").append(mount2).append(" || exit 63\n");
            sb.append("mount -t functionfs ").append(name2).append(" ").append(mount2).append(" || exit 64\n");
            sb.append("for ffs_wait in $(seq 1 25); do test -e ").append(mount2).append("/ep0 && break; sleep 0.02; done\n");
            sb.append("test -e ").append(mount2).append("/ep0 || exit 64\n");
            sb.append("CLASSPATH=").append(apkPathQuoted).append(" /system/bin/app_process /system/bin --nice-name=idroid-usb2-").append(tok)
                    .append(" dev.idroid.panel.UsbBridgeFunctionFsMain ")
                    .append(UsbFunctionFsDescriptors.MODE_PLACEHOLDER).append(" ").append(mount2).append(" ").append(dir).append("/id2 ")
                    .append(ownerPid).append(" \"$owner_start\" </dev/null >").append(dir).append("/worker2.log 2>&1 &\n");
            sb.append("wp2=$!\n");
            sb.append("echo \"$wp2\" >").append(dir).append("/worker2.pid\n");
            sb.append("for i in $(seq 1 50); do\n");
            sb.append("  test -f ").append(dir).append("/id2/worker.ready && break\n");
            sb.append("  kill -0 \"$wp2\" 2>/dev/null || break\n");
            sb.append("  sleep 0.05\n");
            sb.append("done\n");
            sb.append("if test ! -f ").append(dir).append("/id2/worker.ready; then\n");
            sb.append("  cat ").append(dir).append("/worker2.log 2>/dev/null || true\n");
            sb.append("  /system/bin/sh ").append(dir).append("/restore.sh 2>/dev/null || true\n");
            sb.append("  rm -rf ").append(dir).append(" 2>/dev/null || true\n");
            sb.append("  exit 65\n");
            sb.append("fi\n");
        }

        if (includeNcm) {
            sb.append("modprobe usb_f_ncm 2>/dev/null || true\n");
            sb.append("modprobe cdc_ncm 2>/dev/null || true\n");
            sb.append("ncm_dir='").append(ncmFn).append("'\n");
            sb.append("if mkdir \"$ncm_dir\" 2>/dev/null; then\n");
            sb.append("  printf 'ncm%d' >\"$ncm_dir/ifname\" 2>/dev/null || true\n");
            sb.append("else\n");
            sb.append("  for existing_ncm in ").append(gadget).append("/functions/ncm.* ").append(gadget).append("/functions/gsi.ncm; do\n");
            sb.append("    if test -d \"$existing_ncm\"; then ncm_dir=\"$existing_ncm\"; break; fi\n");
            sb.append("  done\n");
            sb.append("fi\n");
        }

        sb.append("linked=0\n");
        sb.append("for link_try in $(seq 1 8); do\n");
        sb.append("  printf '\\n' >").append(gadget).append("/UDC 2>/dev/null || true\n");
        sb.append("  for cf in ").append(config).append("/*; do test -L \"$cf\" && rm -f \"$cf\" 2>/dev/null || true; done\n");
        sb.append("  printf '0x05ac' >").append(gadget).append("/idVendor 2>/dev/null || true\n");
        sb.append("  printf '0x12a8' >").append(gadget).append("/idProduct 2>/dev/null || true\n");
        sb.append("  printf '0x00' >").append(gadget).append("/bDeviceClass 2>/dev/null || true\n");
        sb.append("  printf '0x00' >").append(gadget).append("/bDeviceSubClass 2>/dev/null || true\n");
        sb.append("  printf '0x00' >").append(gadget).append("/bDeviceProtocol 2>/dev/null || true\n");
        sb.append("  if test -d ").append(gadget).append("/strings/0x409; then\n");
        sb.append("    printf 'Apple Inc.' >").append(gadget).append("/strings/0x409/manufacturer 2>/dev/null || true\n");
        sb.append("    printf 'iPhone' >").append(gadget).append("/strings/0x409/product 2>/dev/null || true\n");
        sb.append("    printf '00008110001A2B3C4D5E6F70' >").append(gadget).append("/strings/0x409/serialnumber 2>/dev/null || true\n");
        sb.append("  fi\n");
        if (includeNcm) {
            sb.append("  if ln -s ").append(ffsFn).append(" ").append(config).append("/f0.id").append(tok).append(" 2>/dev/null; then\n");
            sb.append("    if test -n \"$ncm_dir\" && test -d \"$ncm_dir\"; then ln -s \"$ncm_dir\" ").append(config).append("/f9.id").append(tok).append(" 2>/dev/null || true; fi\n");
        } else {
            // Mirror real iPhone multi-configuration layout (bNumConfigurations=3) with independent
            // ffs instances (ffs.id1 -> b.1, ffs.id2 -> b.2, ffs.id3 -> b.3).
            // Only b.3 exposes MI_00 PTP + MI_01 usbmux (0xFF/0xFE/0x02 + Bulk ep1/ep2).
            sb.append("  for ec in b.2 b.3; do\n");
            sb.append("    for cf in ").append(gadget).append("/configs/$ec/*; do test -L \"$cf\" && rm -f \"$cf\" 2>/dev/null || true; done\n");
            sb.append("  done\n");
            sb.append("  mkdir -p ").append(gadget).append("/configs/b.2/strings/0x409 ").append(gadget).append("/configs/b.3/strings/0x409 2>/dev/null || true\n");
            sb.append("  if ln -s ").append(ffsFn1).append(" ").append(config).append("/f0.id1").append(tok).append(" 2>/dev/null; then\n");
            sb.append("    ln -s ").append(ffsFn2).append(" ").append(gadget).append("/configs/b.2/f0.id2").append(tok).append(" 2>/dev/null || true\n");
            sb.append("    ln -s ").append(ffsFn).append(" ").append(gadget).append("/configs/b.3/f0.id3").append(tok).append(" 2>/dev/null || true\n");
        }
        sb.append("    linked=1\n");
        sb.append("    break\n");
        sb.append("  fi\n");
        sb.append("  sleep 0.05\n");
        sb.append("done\n");
        sb.append("test \"$linked\" = 1 || exit 66\n");
        sb.append("sleep 0.35\n");
        sb.append("for w in $(seq 1 30); do\n");
        sb.append("  test \"$(cat ").append(gadget).append("/UDC 2>/dev/null)\" = '").append(controller).append("' && break\n");
        sb.append("  printf '%s' '").append(controller).append("' >").append(gadget).append("/UDC 2>/dev/null && break\n");
        sb.append("  sleep 0.05\n");
        sb.append("done\n");
        sb.append("printf 'OK\\n'\n");
        return sb.toString();
    }

    private static String runSh(String script) throws Exception {
        ProcessBuilder pb = new ProcessBuilder("/system/bin/sh", "-c", script);
        pb.redirectErrorStream(true);
        Process p = pb.start();
        StringBuilder out = new StringBuilder();
        try (BufferedReader br = new BufferedReader(new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                out.append(line).append('\n');
            }
        }
        p.waitFor();
        return out.toString();
    }

    private static final String DISCOVER_GADGET_SCRIPT =
            "for g in /config/usb_gadget/* /sys/kernel/config/usb_gadget/*; do\n"
            + "  test -f \"$g/UDC\" || continue\n"
            + "  u=\"$(cat \"$g/UDC\" 2>/dev/null)\"\n"
            + "  test -n \"$u\" || continue\n"
            + "  for c in \"$g\"/configs/*; do\n"
            + "    test -d \"$c\" || continue\n"
            + "    printf '%s\\t%s\\t%s\\n' \"$(readlink -f \"$g\")\" \"$(readlink -f \"$c\")\" \"$u\"\n"
            + "    exit 0\n"
            + "  done\n"
            + "done\n"
            + "u=\"$(getprop sys.usb.controller 2>/dev/null)\"\n"
            + "if test -z \"$u\" || ! test -e \"/sys/class/udc/$u\"; then u=\"$(ls /sys/class/udc 2>/dev/null | head -n 1)\"; fi\n"
            + "test -n \"$u\" || exit 0\n"
            + "for g in /config/usb_gadget/g1 /sys/kernel/config/usb_gadget/g1 /config/usb_gadget/* /sys/kernel/config/usb_gadget/*; do\n"
            + "  test -f \"$g/UDC\" || continue\n"
            + "  for c in \"$g\"/configs/*; do\n"
            + "    test -d \"$c\" || continue\n"
            + "    printf '%s\\t%s\\t%s\\n' \"$(readlink -f \"$g\")\" \"$(readlink -f \"$c\")\" \"$u\"\n"
            + "    exit 0\n"
            + "  done\n"
            + "done\n";
}
