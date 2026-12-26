package org.windowsios.android;

final class JitSize {
    static int parse(String text) {
        String value = text.trim();
        if (!value.matches("[0-9]+")) throw new IllegalArgumentException();
        int mib = Integer.parseInt(value);
        if (mib < 256 || mib > 2048) throw new IllegalArgumentException();
        return mib;
    }
}
