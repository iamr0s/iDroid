// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardOpenOption;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

// Run against the panel APK with app_process. Change the file just after tail samples its length.
public class LogTailTest {
    private static void check(String initial, int limit, String append, String expected) throws Exception {
        File log = File.createTempFile("tail", ".log");
        try {
            Files.write(log.toPath(), initial.getBytes(StandardCharsets.UTF_8));
            ByteArrayOutputStream zip = new ByteArrayOutputStream();
            try (ZipOutputStream out = new ZipOutputStream(zip) {
                @Override public void putNextEntry(ZipEntry entry) throws IOException {
                    super.putNextEntry(entry);
                    if (append == null) Files.write(log.toPath(), new byte[0]);
                    else Files.write(log.toPath(), append.getBytes(StandardCharsets.UTF_8), StandardOpenOption.APPEND);
                }
            }) {
                LogShare.tail(out, "test.log", log, limit);
            }
            try (ZipInputStream in = new ZipInputStream(new ByteArrayInputStream(zip.toByteArray()))) {
                if (in.getNextEntry() == null) throw new AssertionError();
                ByteArrayOutputStream data = new ByteArrayOutputStream();
                for (int b; (b = in.read()) >= 0;) data.write(b);
                String actual = data.toString("UTF-8").replaceFirst("^\\[the first [^\\n]+\\]\\n", "");
                if (!expected.equals(actual)) throw new AssertionError("Got " + actual);
            }
        } finally {
            log.delete();
        }
    }

    public static void main(String[] args) throws Exception {
        FutureTask<Void> task = new FutureTask<>(() -> {
            check("aaa\nbbb\n", 6, null, "");
            check("aaa\nbbb\n", 6, "new\n", "bbb\n");
            check("aaa\nbbb\n", 4, "", "bbb\n");
            check("aaa\nbbb\n", 8, "new\n", "aaa\nbbb\n");
            check("xx" + new String(new char[70000]) + "\nbbb\n", 70006, "", "bbb\n");
            check("unfinished", 3, "", "");
            return null;
        });
        Thread reader = new Thread(task);
        reader.setDaemon(true);
        reader.start();
        task.get(5, TimeUnit.SECONDS);
        System.out.println("LogTail OK");
    }
}
