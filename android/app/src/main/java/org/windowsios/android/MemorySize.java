package org.windowsios.android;

final class MemorySize {
    static long parse(String text) {
        String value = text.trim();
        if (!value.matches("[0-9]+")) throw new IllegalArgumentException();
        try {
            long mib = Long.parseLong(value);
            if (mib < 1024 || mib > (Long.MAX_VALUE >>> 20)) throw new IllegalArgumentException();
            return mib;
        } catch (NumberFormatException exception) {
            throw new IllegalArgumentException(exception);
        }
    }
}
