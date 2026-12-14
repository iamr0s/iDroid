// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.os.IBinder;
import android.os.Parcel;
import android.os.ParcelFileDescriptor;
import android.os.RemoteException;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;

import java.io.File;
import java.io.FileDescriptor;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * UID-0 ConfigFS + FunctionFS Apple USB Device controller (0x05AC:0x12A8) executed inside
 * {@link PrivilegeRootServer} (via Direct Root or Shizuku-Root).
 *
 * <p>Losslessly snapshots the host phone's original {@code /config/usb_gadget/g1} state (UDC,
 * VID/PID, strings, MaxPower, and active {@code configs/b.1/*} function symlinks) before binding
 * FunctionFS {@code ffs.idroid}, passes Bulk IN ({@code ep1}) and Bulk OUT ({@code ep2})
 * {@link ParcelFileDescriptor}s back to the app, handles {@code ep0} Apple vendor control requests
 * (including Wired CarPlay Role Switch {@code 0x51}), and restores the exact original OEM USB
 * gadget configuration on disable, server cleanup, or client Binder death.
 */
public final class UsbGadgetController implements PrivilegeRootServer.ExtensionHandler {
    private static final String TAG = "iDroidUsbGadget";

    // Matches tools/fwprep/registry.go: chip-id=0x8110, unique-chip-id=0x001A2B3C4D5E6F70.
    // Apple A12+ USB iSerialNumber encodes the 24 uppercase hex digits without hyphen so
    // AppleMobileDeviceService (3uTools) and usbmuxd derive UDID "00008110-001A2B3C4D5E6F70".
    static final String DEFAULT_GUEST_UDID = "00008110-001A2B3C4D5E6F70";

    private static final String GADGET_ROOT = "/config/usb_gadget/g1";
    private static final String FFS_MOUNT_DIR = "/dev/usb-ffs/idroid";
    private static final String FFS_FUNC_NAME = "ffs.idroid";

    private static final int FUNCTIONFS_DESCRIPTORS_MAGIC_V2 = 3;
    private static final int FUNCTIONFS_STRINGS_MAGIC = 2;
    private static final int FUNCTIONFS_HAS_FS_DESC = 1;
    private static final int FUNCTIONFS_HAS_HS_DESC = 2;
    private static final int FUNCTIONFS_HAS_SS_DESC = 4;
    private static final int FUNCTIONFS_SETUP = 4;

    private final Object lock = new Object();
    private GadgetSnapshot snapshot;
    private FileDescriptor ep0Fd;
    private FileDescriptor ep1InFd;
    private FileDescriptor ep2OutFd;
    private Thread ep0Thread;
    private volatile boolean active;
    private volatile boolean roleSwitchRequested;
    private IBinder watchedClient;
    private IBinder.DeathRecipient deathRecipient;

    private static final class SymlinkBackup {
        final String linkPath;
        final String targetPath;

        SymlinkBackup(String linkPath, String targetPath) {
            this.linkPath = linkPath;
            this.targetPath = targetPath;
        }
    }

    private static final class GadgetSnapshot {
        final Map<String, String> attrs = new LinkedHashMap<>();
        final List<SymlinkBackup> configLinks = new ArrayList<>();
        String configDirPath;
        String udcName;
    }

    private static final String[] SNAPSHOT_REL_ATTRS = {
            "idVendor",
            "idProduct",
            "bcdDevice",
            "bcdUSB",
            "bDeviceClass",
            "bDeviceSubClass",
            "bDeviceProtocol",
            "os_desc/use",
            "strings/0x409/manufacturer",
            "strings/0x409/product",
            "strings/0x409/serialnumber",
    };

    @Override
    public boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        switch (code) {
            case PrivilegeRootServer.CODE_USB_ENABLE: {
                data.enforceInterface(PrivilegeRootServer.DESCRIPTOR);
                String udid = data.readString();
                boolean keepAdb = data.readInt() != 0;
                IBinder clientWatcher = data.readStrongBinder();
                try {
                    ParcelFileDescriptor[] eps = enableLockedEntry(udid, keepAdb, clientWatcher);
                    if (reply != null) {
                        reply.writeNoException();
                        reply.writeInt(1);
                        eps[0].writeToParcel(reply, ParcelFileDescriptor.PARCELABLE_WRITE_RETURN_VALUE);
                        eps[1].writeToParcel(reply, ParcelFileDescriptor.PARCELABLE_WRITE_RETURN_VALUE);
                    } else {
                        try { eps[0].close(); } catch (IOException ignored) { }
                        try { eps[1].close(); } catch (IOException ignored) { }
                    }
                } catch (Throwable t) {
                    Log.e(TAG, "Failed enabling Apple USB gadget", t);
                    if (reply != null) {
                        reply.writeNoException();
                        reply.writeInt(0);
                        reply.writeString(t.getMessage() != null ? t.getMessage() : t.getClass().getSimpleName());
                    }
                }
                return true;
            }
            case PrivilegeRootServer.CODE_USB_DISABLE: {
                data.enforceInterface(PrivilegeRootServer.DESCRIPTOR);
                disableAndRestore();
                if (reply != null) {
                    reply.writeNoException();
                    reply.writeInt(1);
                }
                return true;
            }
            case PrivilegeRootServer.CODE_USB_ROLE_NCM: {
                data.enforceInterface(PrivilegeRootServer.DESCRIPTOR);
                int wValue = data.readInt();
                synchronized (lock) {
                    if (active && snapshot != null) {
                        enableWiredCarPlayNcmComposite(new File(GADGET_ROOT), snapshot, wValue);
                    }
                    if (reply != null) {
                        reply.writeNoException();
                        reply.writeInt(active ? 1 : 0);
                    }
                }
                return true;
            }
            case PrivilegeRootServer.CODE_USB_STATUS: {
                data.enforceInterface(PrivilegeRootServer.DESCRIPTOR);
                synchronized (lock) {
                    if (reply != null) {
                        reply.writeNoException();
                        reply.writeInt(active ? 1 : 0);
                        reply.writeInt(roleSwitchRequested ? 1 : 0);
                        reply.writeString(snapshot != null && snapshot.udcName != null ? snapshot.udcName : "");
                    }
                }
                return true;
            }
            default:
                return false;
        }
    }

    @Override
    public void onCleanup() {
        disableAndRestore();
    }

    private ParcelFileDescriptor[] enableLockedEntry(String udid, boolean keepAdb, IBinder clientWatcher)
            throws IOException, ErrnoException {
        synchronized (lock) {
            if (active) {
                disableLocked();
            }
            File gadgetDir = new File(GADGET_ROOT);
            if (!gadgetDir.isDirectory()) {
                throw new IOException("ConfigFS USB gadget missing: " + GADGET_ROOT);
            }

            GadgetSnapshot snap = captureSnapshot(gadgetDir);
            if (snap.udcName == null || snap.udcName.isEmpty()) {
                snap.udcName = detectFallbackUdc();
            }
            if (snap.udcName == null || snap.udcName.isEmpty()) {
                throw new IOException("No active UDC controller found under /sys/class/udc");
            }
            this.snapshot = snap;
            this.roleSwitchRequested = false;

            boolean succeeded = false;
            try {
                File funcDir = new File(gadgetDir, "functions/" + FFS_FUNC_NAME);
                if (!funcDir.exists() && !funcDir.mkdirs()) {
                    throw new IOException("Cannot create ConfigFS function " + funcDir);
                }
                ensureFunctionFsMounted();

                File ep0File = new File(FFS_MOUNT_DIR, "ep0");
                ep0Fd = Os.open(ep0File.getPath(), OsConstants.O_RDWR | OsConstants.O_CLOEXEC, 0);
                writeAllFd(ep0Fd, buildFunctionFsV2Descriptors());
                writeAllFd(ep0Fd, buildFunctionFsStrings());

                ep1InFd = Os.open(new File(FFS_MOUNT_DIR, "ep1").getPath(),
                        OsConstants.O_RDWR | OsConstants.O_CLOEXEC, 0);
                ep2OutFd = Os.open(new File(FFS_MOUNT_DIR, "ep2").getPath(),
                        OsConstants.O_RDWR | OsConstants.O_CLOEXEC, 0);

                writeAttr(new File(gadgetDir, "UDC"), "\n");
                removeConfigFunctionLinks(new File(snap.configDirPath), keepAdb);

                String usbSerial = normalizeUsbSerial(udid);
                writeAttrIfExists(new File(gadgetDir, "os_desc/use"), "0\n");
                writeAttr(new File(gadgetDir, "idVendor"), "0x05ac\n");
                writeAttr(new File(gadgetDir, "idProduct"), "0x12a8\n");
                writeAttr(new File(gadgetDir, "bcdUSB"), "0x0200\n");
                writeAttr(new File(gadgetDir, "bDeviceClass"), "0x00\n");
                writeAttr(new File(gadgetDir, "bDeviceSubClass"), "0x00\n");
                writeAttr(new File(gadgetDir, "bDeviceProtocol"), "0x00\n");
                writeAttr(new File(gadgetDir, "strings/0x409/manufacturer"), "Apple Inc.\n");
                writeAttr(new File(gadgetDir, "strings/0x409/product"), "iPhone\n");
                writeAttr(new File(gadgetDir, "strings/0x409/serialnumber"), usbSerial + "\n");
                writeAttrIfExists(new File(snap.configDirPath, "strings/0x409/configuration"),
                        "USB Configuration\n");

                File linkFile = new File(snap.configDirPath, "f_idroid_mux");
                if (linkFile.exists()) linkFile.delete();
                Os.symlink(funcDir.getPath(), linkFile.getPath());

                active = true;
                startEp0EventThread(ep0Fd, gadgetDir, snap);
                writeAttr(new File(gadgetDir, "UDC"), snap.udcName + "\n");

                armDeathRecipientLocked(clientWatcher);

                ParcelFileDescriptor pfdIn = ParcelFileDescriptor.dup(ep1InFd);
                ParcelFileDescriptor pfdOut = ParcelFileDescriptor.dup(ep2OutFd);
                succeeded = true;
                return new ParcelFileDescriptor[]{pfdIn, pfdOut};
            } finally {
                if (!succeeded) {
                    disableLocked();
                }
            }
        }
    }

    public void disableAndRestore() {
        synchronized (lock) {
            disableLocked();
        }
    }

    private void disableLocked() {
        active = false;
        disarmDeathRecipientLocked();
        closeQuietly(ep1InFd);
        ep1InFd = null;
        closeQuietly(ep2OutFd);
        ep2OutFd = null;
        closeQuietly(ep0Fd);
        ep0Fd = null;

        Thread t = ep0Thread;
        ep0Thread = null;
        if (t != null) {
            t.interrupt();
        }

        GadgetSnapshot snap = this.snapshot;
        this.snapshot = null;
        if (snap == null) return;

        File gadgetDir = new File(GADGET_ROOT);
        try {
            writeAttrIfExists(new File(gadgetDir, "UDC"), "\n");
            File cfgDir = new File(snap.configDirPath);
            removeAllConfigFunctionLinks(cfgDir);

            for (Map.Entry<String, String> e : snap.attrs.entrySet()) {
                writeAttrIfExists(new File(gadgetDir, e.getKey()), e.getValue());
            }
            for (SymlinkBackup link : snap.configLinks) {
                try {
                    Os.symlink(link.targetPath, link.linkPath);
                } catch (ErrnoException ex) {
                    Log.w(TAG, "Restore symlink failed: " + link.linkPath + " -> " + link.targetPath, ex);
                }
            }
            if (snap.udcName != null && !snap.udcName.isEmpty()) {
                writeAttrIfExists(new File(gadgetDir, "UDC"), snap.udcName + "\n");
            }
            Log.i(TAG, "Restored original USB gadget state (UDC=" + snap.udcName + ")");
        } catch (Throwable err) {
            Log.e(TAG, "Error restoring USB gadget snapshot", err);
        }
    }

    private void armDeathRecipientLocked(IBinder clientWatcher) {
        disarmDeathRecipientLocked();
        if (clientWatcher == null) return;
        IBinder.DeathRecipient dr = this::disableAndRestore;
        try {
            clientWatcher.linkToDeath(dr, 0);
            this.watchedClient = clientWatcher;
            this.deathRecipient = dr;
        } catch (RemoteException e) {
            disableLocked();
        }
    }

    private void disarmDeathRecipientLocked() {
        if (watchedClient != null && deathRecipient != null) {
            try {
                watchedClient.unlinkToDeath(deathRecipient, 0);
            } catch (Throwable ignored) {
            }
        }
        watchedClient = null;
        deathRecipient = null;
    }

    private void startEp0EventThread(FileDescriptor fd, File gadgetDir, GadgetSnapshot snap) {
        Thread th = new Thread(() -> {
            byte[] ev = new byte[12];
            while (active) {
                try {
                    int n = Os.read(fd, ev, 0, ev.length);
                    if (n < 12) continue;
                    int bRequestType = ev[0] & 0xFF;
                    int bRequest = ev[1] & 0xFF;
                    int wValue = (ev[2] & 0xFF) | ((ev[3] & 0xFF) << 8);
                    int wLength = (ev[6] & 0xFF) | ((ev[7] & 0xFF) << 8);
                    int eventType = ev[8] & 0xFF;
                    if (eventType != FUNCTIONFS_SETUP) continue;

                    boolean dirIn = (bRequestType & 0x80) != 0;
                    if ((bRequestType & 0x60) == 0x40 && bRequest == 0x51) {
                        // Apple Wired CarPlay USB Role Switch / NCM request (bRequest = 0x51).
                        roleSwitchRequested = true;
                        if (!dirIn) {
                            Os.read(fd, new byte[0], 0, 0);
                        } else {
                            Os.write(fd, new byte[Math.min(wLength, 4)], 0, Math.min(wLength, 4));
                        }
                        enableWiredCarPlayNcmComposite(gadgetDir, snap, wValue);
                    } else if (dirIn) {
                        byte[] resp = new byte[Math.min(Math.max(wLength, 0), 64)];
                        Os.write(fd, resp, 0, resp.length);
                    } else {
                        byte[] sink = new byte[Math.min(Math.max(wLength, 0), 64)];
                        Os.read(fd, sink, 0, sink.length);
                    }
                } catch (ErrnoException | IOException e) {
                    if (!active) break;
                }
            }
        }, "idroid-usb-ep0");
        th.setDaemon(true);
        ep0Thread = th;
        th.start();
    }

    private void enableWiredCarPlayNcmComposite(File gadgetDir, GadgetSnapshot snap, int wValue) {
        if (wValue == 0) return;
        synchronized (lock) {
            if (!active) return;
            File ncmFunc = new File(gadgetDir, "functions/ncm.gs6");
            if (!ncmFunc.isDirectory()) {
                ncmFunc = new File(gadgetDir, "functions/gsi.ncm");
            }
            if (!ncmFunc.isDirectory()) {
                Log.w(TAG, "CarPlay Role Switch 0x51 received, no kernel NCM function pre-registered");
                return;
            }
            try {
                File ncmLink = new File(snap.configDirPath, "f_idroid_ncm");
                if (!ncmLink.exists()) {
                    writeAttr(new File(gadgetDir, "UDC"), "\n");
                    writeAttr(new File(gadgetDir, "idProduct"), "0x12a8\n");
                    Os.symlink(ncmFunc.getPath(), ncmLink.getPath());
                    writeAttr(new File(gadgetDir, "UDC"), snap.udcName + "\n");
                    Log.i(TAG, "Activated Wired CarPlay CDC-NCM composite function: " + ncmFunc.getName());
                }
            } catch (Throwable t) {
                Log.w(TAG, "Failed adding CDC-NCM function on Role Switch 0x51", t);
            }
        }
    }

    private static GadgetSnapshot captureSnapshot(File gadgetDir) throws IOException {
        GadgetSnapshot snap = new GadgetSnapshot();
        snap.udcName = readAttrTrimmed(new File(gadgetDir, "UDC"));
        for (String rel : SNAPSHOT_REL_ATTRS) {
            File f = new File(gadgetDir, rel);
            if (f.isFile()) {
                snap.attrs.put(rel, readRawAttr(f));
            }
        }
        File cfgDir = new File(gadgetDir, "configs/b.1");
        if (!cfgDir.isDirectory()) {
            File configsRoot = new File(gadgetDir, "configs");
            File[] children = configsRoot.listFiles(File::isDirectory);
            if (children != null && children.length > 0) cfgDir = children[0];
        }
        snap.configDirPath = cfgDir.getPath();
        String cfgRelPrefix = snap.configDirPath.substring(gadgetDir.getPath().length() + 1);
        for (String sub : new String[]{"MaxPower", "bmAttributes", "strings/0x409/configuration"}) {
            File f = new File(cfgDir, sub);
            if (f.isFile()) {
                snap.attrs.put(cfgRelPrefix + "/" + sub, readRawAttr(f));
            }
        }
        File[] entries = cfgDir.listFiles();
        if (entries != null) {
            for (File entry : entries) {
                try {
                    String target = Os.readlink(entry.getPath());
                    if (target != null && !target.isEmpty()) {
                        snap.configLinks.add(new SymlinkBackup(entry.getPath(), target));
                    }
                } catch (ErrnoException ignored) {
                }
            }
        }
        return snap;
    }

    private static void removeConfigFunctionLinks(File cfgDir, boolean keepAdb) {
        File[] entries = cfgDir.listFiles();
        if (entries == null) return;
        for (File entry : entries) {
            try {
                String target = Os.readlink(entry.getPath());
                if (target != null) {
                    if (keepAdb && target.endsWith("/ffs.adb")) continue;
                    Os.remove(entry.getPath());
                }
            } catch (ErrnoException ignored) {
            }
        }
    }

    private static void removeAllConfigFunctionLinks(File cfgDir) {
        removeConfigFunctionLinks(cfgDir, false);
    }

    private static void ensureFunctionFsMounted() throws IOException {
        File mountDir = new File(FFS_MOUNT_DIR);
        if (new File(mountDir, "ep0").exists()) return;
        if (!mountDir.isDirectory() && !mountDir.mkdirs()) {
            throw new IOException("Cannot create FunctionFS mount dir " + FFS_MOUNT_DIR);
        }
        Process p = new ProcessBuilder("mount", "-t", "functionfs", "idroid", FFS_MOUNT_DIR).start();
        try {
            int rc = p.waitFor();
            if (rc != 0 && !new File(mountDir, "ep0").exists()) {
                throw new IOException("mount -t functionfs idroid failed with rc=" + rc);
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new IOException("Interrupted mounting FunctionFS", e);
        }
    }

    private static String detectFallbackUdc() {
        File[] udcs = new File("/sys/class/udc").listFiles();
        if (udcs != null && udcs.length > 0) {
            return udcs[0].getName();
        }
        return "";
    }

    static String normalizeUsbSerial(String udid) {
        String raw = (udid != null && !udid.trim().isEmpty()) ? udid.trim() : DEFAULT_GUEST_UDID;
        String stripped = raw.replace("-", "").toUpperCase(Locale.US);
        if (stripped.matches("[0-9A-F]{24}") || stripped.matches("[0-9A-F]{40}")) {
            return stripped;
        }
        return DEFAULT_GUEST_UDID.replace("-", "");
    }

    static byte[] buildFunctionFsV2Descriptors() {
        ByteBuffer b = ByteBuffer.allocate(105).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(FUNCTIONFS_DESCRIPTORS_MAGIC_V2);
        b.putInt(105);
        b.putInt(FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC | FUNCTIONFS_HAS_SS_DESC);
        b.putInt(3);
        b.putInt(3);
        b.putInt(5);

        putInterfaceDesc(b);
        putBulkEndpointDesc(b, (byte) 0x81, (short) 64);
        putBulkEndpointDesc(b, (byte) 0x02, (short) 64);

        putInterfaceDesc(b);
        putBulkEndpointDesc(b, (byte) 0x81, (short) 512);
        putBulkEndpointDesc(b, (byte) 0x02, (short) 512);

        putInterfaceDesc(b);
        putBulkEndpointDesc(b, (byte) 0x81, (short) 1024);
        putSsCompanionDesc(b);
        putBulkEndpointDesc(b, (byte) 0x02, (short) 1024);
        putSsCompanionDesc(b);

        return b.array();
    }

    private static void putInterfaceDesc(ByteBuffer b) {
        b.put((byte) 9);
        b.put((byte) 4);
        b.put((byte) 0);
        b.put((byte) 0);
        b.put((byte) 2);
        b.put((byte) 0xFF);
        b.put((byte) 0xFE);
        b.put((byte) 0x02);
        b.put((byte) 1);
    }

    private static void putBulkEndpointDesc(ByteBuffer b, byte addr, short maxPacket) {
        b.put((byte) 7);
        b.put((byte) 5);
        b.put(addr);
        b.put((byte) 0x02);
        b.putShort(maxPacket);
        b.put((byte) 0);
    }

    private static void putSsCompanionDesc(ByteBuffer b) {
        b.put((byte) 6);
        b.put((byte) 0x30);
        b.put((byte) 0);
        b.put((byte) 0);
        b.putShort((short) 0);
    }

    static byte[] buildFunctionFsStrings() {
        byte[] str = "Apple Mobile Device\0".getBytes(StandardCharsets.US_ASCII);
        int total = 16 + 2 + str.length;
        ByteBuffer b = ByteBuffer.allocate(total).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(FUNCTIONFS_STRINGS_MAGIC);
        b.putInt(total);
        b.putInt(1);
        b.putInt(1);
        b.putShort((short) 0x0409);
        b.put(str);
        return b.array();
    }

    private static void writeAllFd(FileDescriptor fd, byte[] bytes) throws ErrnoException, IOException {
        int off = 0;
        while (off < bytes.length) {
            int w = Os.write(fd, bytes, off, bytes.length - off);
            if (w <= 0) throw new IOException("Short write on FunctionFS ep0");
            off += w;
        }
    }

    private static String readRawAttr(File f) throws IOException {
        try (FileInputStream in = new FileInputStream(f)) {
            byte[] buf = new byte[512];
            int n = in.read(buf);
            return n > 0 ? new String(buf, 0, n, StandardCharsets.UTF_8) : "";
        }
    }

    private static String readAttrTrimmed(File f) throws IOException {
        return f.isFile() ? readRawAttr(f).trim() : "";
    }

    private static void writeAttr(File f, String val) throws IOException {
        try (FileOutputStream out = new FileOutputStream(f)) {
            out.write(val.getBytes(StandardCharsets.UTF_8));
        }
    }

    private static void writeAttrIfExists(File f, String val) {
        if (!f.exists()) return;
        try {
            writeAttr(f, val);
        } catch (IOException e) {
            Log.w(TAG, "Cannot write ConfigFS attr " + f + ": " + e.getMessage());
        }
    }

    private static void closeQuietly(FileDescriptor fd) {
        if (fd == null || !fd.valid()) return;
        try {
            Os.close(fd);
        } catch (ErrnoException ignored) {
        }
    }
}
