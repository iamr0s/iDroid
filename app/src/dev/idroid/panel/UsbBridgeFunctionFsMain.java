// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.system.Os;
import android.system.OsConstants;
import android.system.StructPollfd;

import java.io.File;
import java.io.FileDescriptor;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;

/**
 * Privileged FunctionFS EP0 holder executed via root {@code app_process}.
 *
 * <p>Writes mode-specific descriptors ({@code usbmux} {@code 0xFF/0xFE/0x02} or CarPlay
 * {@code iAP2} {@code 0xFF/0xF0/0x00}), hands {@code ep1}/{@code ep2} to the app UID
 * ({@code chown}/{@code chmod 0660}), tracks {@code FUNCTIONFS_ENABLE} via {@code ffs.enabled},
 * and (in {@code carplay_iap2} mode) handles EP0 {@code 0x53}/{@code 0x45}/{@code 0x51}
 * role-switch control transfers through {@link UsbEp0RolePolicy}.
 */
public final class UsbBridgeFunctionFsMain {
    private UsbBridgeFunctionFsMain() {}

    public static void main(String[] args) throws Exception {
        if (args.length < 5) {
            throw new IllegalArgumentException(
                    "Usage: <mode: usbmux|carplay_iap2> <mountDir> <stateDir> <ownerPid> <ownerStart>");
        }
        String mode = args[0];
        File mountDir = new File(args[1]);
        File stateDir = new File(args[2]);
        int ownerPid = Integer.parseInt(args[3]);
        String ownerStart = args[4];
        int ownerUid = resolveOwnerUid(ownerPid);
        boolean isCarPlay = UsbFunctionFsDescriptors.MODE_CARPLAY_IAP2.equals(mode);

        Thread watchdog = new Thread(() -> {
            try {
                while (ownerAlive(ownerPid, ownerStart)) {
                    Thread.sleep(250);
                }
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
            System.exit(0);
        }, "idroid-usb-owner");
        watchdog.setDaemon(true);
        watchdog.start();

        File ep0File = new File(mountDir, "ep0");
        FileDescriptor ep0 = Os.open(ep0File.getAbsolutePath(), OsConstants.O_RDWR | OsConstants.O_CLOEXEC, 0);
        try {
            byte[] desc = UsbFunctionFsDescriptors.descriptors(mode);
            byte[] strs = UsbFunctionFsDescriptors.strings(mode);
            Os.write(ep0, desc, 0, desc.length);
            Os.write(ep0, strs, 0, strs.length);

            grantBulkEndpointAccess(mountDir, ownerUid);

            writeAtomic(new File(stateDir, "worker.ready"), String.valueOf(Os.getpid()));

            UsbEp0RolePolicy policy = isCarPlay ? new UsbEp0RolePolicy(1L, 128) : null;
            long generation = 1L;
            long tokenSeq = 1L;
            StructPollfd poll = new StructPollfd();
            poll.fd = ep0;
            poll.events = (short) OsConstants.POLLIN;
            byte[] eventBuf = new byte[12 * 4];

            while (ownerAlive(ownerPid, ownerStart)) {
                int ready = Os.poll(new StructPollfd[]{poll}, 250);
                if (ready == 0) continue;
                if ((poll.revents & (OsConstants.POLLHUP | OsConstants.POLLERR)) != 0) break;
                int read = Os.read(ep0, eventBuf, 0, eventBuf.length);
                if (read < 12) continue;

                for (int offset = 0; offset + 12 <= read; offset += 12) {
                    int eventType = eventBuf[offset + 8] & 0xFF;
                    // FUNCTIONFS_BIND=0, UNBIND=1, ENABLE=2, DISABLE=3, SETUP=4
                    if (eventType == 1 || eventType == 3) {
                        generation++;
                        if (policy != null) policy.advanceGeneration(generation);
                        Files.deleteIfExists(new File(stateDir, "ffs.enabled").toPath());
                        continue;
                    }
                    if (eventType == 2) {
                        grantBulkEndpointAccess(mountDir, ownerUid);
                        writeAtomic(new File(stateDir, "ffs.enabled"), String.valueOf(generation));
                        continue;
                    }
                    if (eventType != 4) continue;

                    byte[] setup = new byte[8];
                    System.arraycopy(eventBuf, offset, setup, 0, 8);
                    int reqType = setup[0] & 0xFF;
                    boolean dirIn = (reqType & 0x80) != 0;
                    int wLength = ByteBuffer.wrap(setup).order(ByteOrder.LITTLE_ENDIAN).getShort(6) & 0xFFFF;

                    if (policy == null) {
                        // In usbmux mode, stall unsupported vendor setup requests cleanly.
                        stallSetup(ep0, dirIn);
                        continue;
                    }

                    long token = tokenSeq++;
                    UsbEp0RolePolicy.Context ctx = new UsbEp0RolePolicy.Context(
                            generation,
                            UsbEp0RolePolicy.Role.DEVICE,
                            dirIn ? UsbEp0RolePolicy.Phase.IN_DATA : UsbEp0RolePolicy.Phase.OUT_NO_DATA,
                            true,
                            Math.max(wLength, 64));
                    UsbEp0RolePolicy.Decision decision = policy.prepare(setup, token, ctx);
                    if (decision instanceof UsbEp0RolePolicy.Decision.Reply) {
                        byte[] payload = ((UsbEp0RolePolicy.Decision.Reply) decision).responseBytes();
                        boolean ok = false;
                        try {
                            if (dirIn) {
                                Os.write(ep0, payload, 0, payload.length);
                            } else {
                                Os.read(ep0, new byte[0], 0, 0);
                            }
                            ok = true;
                        } catch (Exception ignored) {
                        }
                        UsbEp0RolePolicy.Completion comp = policy.completeStatus(
                                token, generation, UsbEp0RolePolicy.Phase.STATUS, ok);
                        if (comp instanceof UsbEp0RolePolicy.Completion.RoleRequestQueued) {
                            int selector = ((UsbEp0RolePolicy.Completion.RoleRequestQueued) comp).selector;
                            writeAtomic(new File(stateDir, "role.request"), generation + ":" + selector);
                        }
                    } else {
                        stallSetup(ep0, dirIn);
                    }
                }
            }
        } finally {
            try { Files.deleteIfExists(new File(stateDir, "ffs.enabled").toPath()); } catch (Exception ignored) {}
            try { Files.deleteIfExists(new File(stateDir, "worker.ready").toPath()); } catch (Exception ignored) {}
            try { Os.close(ep0); } catch (Exception ignored) {}
        }
    }

    private static void stallSetup(FileDescriptor ep0, boolean dirIn) {
        try {
            if (dirIn) Os.read(ep0, new byte[0], 0, 0);
            else Os.write(ep0, new byte[0], 0, 0);
        } catch (Exception ignored) {
        }
    }

    private static void writeAtomic(File target, String content) {
        try {
            File tmp = new File(target.getParentFile(), target.getName() + ".tmp");
            Files.write(tmp.toPath(), content.getBytes(StandardCharsets.UTF_8));
            Files.move(tmp.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING);
        } catch (Exception ignored) {
        }
    }

    private static int resolveOwnerUid(int pid) {
        try {
            return Os.stat("/proc/" + pid).st_uid;
        } catch (Exception e) {
            return -1;
        }
    }

    private static void grantBulkEndpointAccess(File mountDir, int ownerUid) {
        for (String name : new String[]{"ep1", "ep2"}) {
            File ep = new File(mountDir, name);
            if (!ep.exists()) continue;
            try {
                if (ownerUid > 0) Os.chown(ep.getAbsolutePath(), ownerUid, ownerUid);
                Os.chmod(ep.getAbsolutePath(), 0660);
            } catch (Exception ignored) {
            }
        }
    }

    private static boolean ownerAlive(int pid, String expectedStart) {
        try {
            String stat = new String(
                    Files.readAllBytes(new File("/proc/" + pid + "/stat").toPath()),
                    StandardCharsets.UTF_8);
            int rparen = stat.lastIndexOf(')');
            if (rparen < 0) return false;
            String[] tail = stat.substring(rparen + 2).trim().split("\\s+");
            return tail.length > 19 && expectedStart.equals(tail[19]);
        } catch (Exception e) {
            return false;
        }
    }
}
