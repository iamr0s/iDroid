// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

public final class HostPrivilegeTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) {
        check(HostPrivilege.isValidHardwareMac("AA:BB:CC:11:22:33"), "valid upper MAC");
        check(HostPrivilege.isValidHardwareMac("aa:bb:cc:11:22:33"), "valid lower MAC");
        check(!HostPrivilege.isValidHardwareMac(null), "null MAC");
        check(!HostPrivilege.isValidHardwareMac("00:00:00:00:00:00"), "zero MAC");
        check(!HostPrivilege.isValidHardwareMac("02:00:00:00:00:00"), "redacted Android MAC");
        check(!HostPrivilege.isValidHardwareMac("02:00:00:00:00:01"), "synthetic MAC 1");
        check(!HostPrivilege.isValidHardwareMac("GG:BB:CC:11:22:33"), "non-hex MAC");

        check(HostPrivilege.Mode.fromKey("off") == HostPrivilege.Mode.OFF, "mode off");
        check(HostPrivilege.Mode.fromKey("shizuku") == HostPrivilege.Mode.SHIZUKU, "mode shizuku");
        check(HostPrivilege.Mode.fromKey("root") == HostPrivilege.Mode.ROOT, "mode root");
        check(HostPrivilege.Mode.fromKey("auto") == HostPrivilege.Mode.AUTO, "mode auto");
        check(HostPrivilege.Mode.fromKey(null) == HostPrivilege.Mode.AUTO, "mode default");

        check(!HostPrivilege.verifyRootHandshakeToken(""), "empty handshake token rejected");
        check(!HostPrivilege.verifyRootHandshakeToken("forged-token"), "forged handshake token rejected");
    }
}
