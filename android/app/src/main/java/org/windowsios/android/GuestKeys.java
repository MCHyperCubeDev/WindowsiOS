package org.windowsios.android;

final class GuestKeys {
    interface Output { void key(int usage, boolean down); }
    static final int HARDWARE = 1, SCREEN = 2, SHORTCUT = 4;
    private final int[] owners = new int[256];
    private final Output output;

    GuestKeys(Output output) { this.output = output; }

    void set(int usage, int source, boolean down) {
        if (usage <= 0 || usage >= owners.length) return;
        int before = owners[usage];
        int after = down ? before | source : before & ~source;
        owners[usage] = after;
        if ((before == 0) != (after == 0)) output.key(usage, after != 0);
    }

    boolean held(int usage, int source) { return (owners[usage] & source) != 0; }

    void release(int source) {
        for (int usage = 1; usage < owners.length; usage++) set(usage, source, false);
    }
}
