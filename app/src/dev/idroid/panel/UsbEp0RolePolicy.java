// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.HashSet;
import java.util.Set;

/**
 * Pure EP0 vendor role-switch responder policy aligned with CarVeX {@code UsbEp0RolePolicy}:
 * <ul>
 *   <li>{@code 0xC0 / 0x53} (wValue=0, wIndex=0, wLength=4) -> {@code 01 00 00 00}</li>
 *   <li>{@code 0xC0 / 0x45} (wValue=0, wIndex=0, wLength=3) -> {@code 03 03 03}</li>
 *   <li>{@code 0x40 / 0x51} (wIndex=0, wLength=0, wValue<=1) -> ACKs status and queues role switch</li>
 * </ul>
 */
public final class UsbEp0RolePolicy {
    public enum Role { DEVICE, HOST, SWITCHING }
    public enum Phase { IN_DATA, OUT_NO_DATA, STATUS }
    public enum Error {
        STALE_GENERATION,
        CONTROL_PHASE_INVALID,
        CONTROL_LENGTH_MISMATCH,
        SCHEMA_UNSUPPORTED,
        LOCAL_BUDGET_EXCEEDED
    }

    public static final class Context {
        public final long generation;
        public final Role role;
        public final Phase phase;
        public final boolean ep0Ready;
        public final int responseCapacity;

        public Context(long generation, Role role, Phase phase, boolean ep0Ready, int responseCapacity) {
            this.generation = generation;
            this.role = role;
            this.phase = phase;
            this.ep0Ready = ep0Ready;
            this.responseCapacity = responseCapacity;
        }
    }

    public static abstract class Decision {
        private Decision() {}

        public static final class Delegate extends Decision {
            public static final Delegate INSTANCE = new Delegate();
        }

        public static final class Stall extends Decision {
            public final Error error;
            public Stall(Error error) { this.error = error; }
        }

        public static final class Reply extends Decision {
            public final long transferToken;
            private final byte[] bytes;
            Reply(long transferToken, byte[] bytes) {
                this.transferToken = transferToken;
                this.bytes = bytes.clone();
            }
            public byte[] responseBytes() { return bytes.clone(); }
        }
    }

    public static abstract class Completion {
        private Completion() {}

        public static final class NoRoleRequest extends Completion {
            public static final NoRoleRequest INSTANCE = new NoRoleRequest();
        }

        public static final class RoleRequestQueued extends Completion {
            public final long generation;
            public final int selector;
            RoleRequestQueued(long generation, int selector) {
                this.generation = generation;
                this.selector = selector;
            }
        }

        public static final class Rejected extends Completion {
            public final Error error;
            Rejected(Error error) { this.error = error; }
        }
    }

    private static final class Pending {
        final long token;
        final Integer roleSelector;
        Pending(long token, Integer roleSelector) {
            this.token = token;
            this.roleSelector = roleSelector;
        }
    }

    private final int maxTransfersPerGeneration;
    private long generation;
    private final Set<Long> usedTokens = new HashSet<>();
    private Pending pending;
    private boolean roleQueued;

    public UsbEp0RolePolicy(long initialGeneration, int maxTransfersPerGeneration) {
        if (initialGeneration < 0 || maxTransfersPerGeneration <= 0) {
            throw new IllegalArgumentException("invalid policy bounds");
        }
        this.generation = initialGeneration;
        this.maxTransfersPerGeneration = maxTransfersPerGeneration;
    }

    public synchronized void advanceGeneration(long next) {
        if (next <= generation) {
            throw new IllegalArgumentException("next generation must strictly increase");
        }
        generation = next;
        pending = null;
        usedTokens.clear();
        roleQueued = false;
    }

    public synchronized Decision prepare(byte[] setup, long transferToken, Context ctx) {
        if (setup == null || setup.length != 8) {
            return new Decision.Stall(Error.CONTROL_LENGTH_MISMATCH);
        }
        int requestType = setup[0] & 0xFF;
        int type = requestType & 0x60;
        if (type == 0 || type == 0x20) {
            return Decision.Delegate.INSTANCE;
        }
        if (type != 0x40) {
            return new Decision.Stall(Error.SCHEMA_UNSUPPORTED);
        }
        if (ctx.generation != generation) {
            return new Decision.Stall(Error.STALE_GENERATION);
        }
        if (ctx.role != Role.DEVICE || !ctx.ep0Ready || pending != null || usedTokens.contains(transferToken)) {
            return new Decision.Stall(Error.CONTROL_PHASE_INVALID);
        }

        int request = setup[1] & 0xFF;
        int value = le16(setup, 2);
        int index = le16(setup, 4);
        int length = le16(setup, 6);
        Integer selector = null;
        byte[] bytes;

        if (requestType == 0xC0 && (request == 0x53 || request == 0x45)) {
            if (ctx.phase != Phase.IN_DATA) {
                return new Decision.Stall(Error.CONTROL_PHASE_INVALID);
            }
            if (value != 0 || index != 0) {
                return new Decision.Stall(Error.SCHEMA_UNSUPPORTED);
            }
            int expected = (request == 0x53) ? 4 : 3;
            if (length != expected || ctx.responseCapacity < expected) {
                return new Decision.Stall(Error.CONTROL_LENGTH_MISMATCH);
            }
            bytes = (request == 0x53)
                    ? new byte[]{1, 0, 0, 0}
                    : new byte[]{3, 3, 3};
        } else if (requestType == 0x40 && request == 0x51) {
            if (ctx.phase != Phase.OUT_NO_DATA) {
                return new Decision.Stall(Error.CONTROL_PHASE_INVALID);
            }
            if (index != 0) {
                return new Decision.Stall(Error.SCHEMA_UNSUPPORTED);
            }
            if (length != 0) {
                return new Decision.Stall(Error.CONTROL_LENGTH_MISMATCH);
            }
            if (value <= 1) {
                selector = value;
            }
            bytes = new byte[0];
        } else {
            return new Decision.Stall(Error.SCHEMA_UNSUPPORTED);
        }

        if (usedTokens.size() >= maxTransfersPerGeneration) {
            return new Decision.Stall(Error.LOCAL_BUDGET_EXCEEDED);
        }
        usedTokens.add(transferToken);
        pending = new Pending(transferToken, selector);
        return new Decision.Reply(transferToken, bytes);
    }

    public synchronized Completion completeStatus(long transferToken, long eventGeneration, Phase phase, boolean ok) {
        if (eventGeneration != generation) {
            return new Completion.Rejected(Error.STALE_GENERATION);
        }
        Pending transfer = pending;
        if (phase != Phase.STATUS || transfer == null || transfer.token != transferToken) {
            return new Completion.Rejected(Error.CONTROL_PHASE_INVALID);
        }
        pending = null;
        if (!ok) {
            return Completion.NoRoleRequest.INSTANCE;
        }
        Integer selector = transfer.roleSelector;
        if (selector == null || roleQueued) {
            return Completion.NoRoleRequest.INSTANCE;
        }
        roleQueued = true;
        return new Completion.RoleRequestQueued(generation, selector);
    }

    private static int le16(byte[] buf, int offset) {
        return (buf[offset] & 0xFF) | ((buf[offset + 1] & 0xFF) << 8);
    }
}
