// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

public class BootStatsTest {
    public static void main(String[] args) {
        if (!BootStats.requestsGpu(java.util.Arrays.asList("ikernel", "--root", "dir", "--gpu", "@host")))
            throw new AssertionError("GPU host");
        if (!BootStats.requestsGpu(java.util.Arrays.asList("ikernel", "--no-qos-nice", "--gpu", "@host")))
            throw new AssertionError("GPU host after a flag without a value");
        for (String[] command : new String[][]{
                {"ikernel", "--no-qos-nice", "--only", "--gpu", "--refresh", "60"},
                {"ikernel", "--only", "--no-qos-nice", "/bin/example", "--gpu", "socket"},
                {"ikernel", "--no-qos-nice", "/bin/example", "--gpu", "socket"},
                {"ikernel", "--root", "dir", "/bin/example", "--gpu", "socket"},
                {"ikernel", "--only", "--gpu", "--refresh", "60"},
                {"ikernel", "--gpu-not", "camera", "--gpu-record", "file"},
                {"ikernel", "--gpu", "@host", "--no-qos-nice", "--gpu", ""},
                {"ikernel", "--gpu"},
                {"ikernel", "--gpu", ""}
        }) {
            if (BootStats.requestsGpu(java.util.Arrays.asList(command))) throw new AssertionError("CPU mode");
        }
        BootStats b = new BootStats(100, 500);
        if (b.ended()) throw new AssertionError();
        BootStats failure = new BootStats(100, 0);
        failure.failed = true;
        if (!failure.ended() || b.ended()) throw new AssertionError();
        b.sample(1100, 500, 60);
        if (b.first != -1 || b.fps != 0) throw new AssertionError();
        b.connection(1200);
        b.home(1400);
        b.sample(2100, 560, 120);
        if (b.first != 2100 || b.fps != 60 || b.displayHz != 120) throw new AssertionError();
        b.sample(3100, 560, 120);
        b.home(3200);
        b.connection(3300);
        if (b.last != 2100 || b.fps != 0 || b.ready != 1400 || b.connected != 1200)
            throw new AssertionError();
        b.resume(9000, 20);
        b.sample(9100, 20, 60);
        if (b.sampled != -1 || b.fps != -1 || b.displayHz != 0 || b.last != 2100)
            throw new AssertionError("stale sample after resume");
        b.sample(11100, 60, 60);
        if (b.fps != 20 || b.displayHz != 60 || b.first != 2100) throw new AssertionError();
        System.out.println("BootStats OK");
    }
}
