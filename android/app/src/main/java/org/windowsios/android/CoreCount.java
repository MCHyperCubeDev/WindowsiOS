package org.windowsios.android;

final class CoreCount {
    static int maximum(int online) {
        return Math.min(online, 8);
    }

    static int parse(String text, int online) {
        int count = Integer.parseInt(text.trim());
        if (count < 4 || count > maximum(online)) throw new IllegalArgumentException();
        return count;
    }
}
