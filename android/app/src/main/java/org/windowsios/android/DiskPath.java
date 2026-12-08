package org.windowsios.android;

import java.util.Locale;

final class DiskPath {
    static String child(String parent, String name) {
        if (name.isEmpty() || name.length() > 255 || ".".equals(name) || "..".equals(name) ||
            name.endsWith(".") || name.endsWith(" "))
            throw new IllegalArgumentException("文件名不能为空，最长 255 个字符，结尾不能是点或空格。");
        for (int index = 0; index < name.length(); index++) {
            char character = name.charAt(index);
            if (character < 32 || "\\/:*?\"<>|".indexOf(character) >= 0)
                throw new IllegalArgumentException("文件名不能包含斜杠、冒号、控制字符或 Windows 不允许的符号。");
        }
        String stem = name.split("\\.", 2)[0].toUpperCase(Locale.ROOT);
        if (stem.matches("CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9]"))
            throw new IllegalArgumentException("这个名字是 Windows 的保留名称，请换一个。");
        String path = "/".equals(parent) ? "/" + name : parent + "/" + name;
        if (path.getBytes(java.nio.charset.StandardCharsets.UTF_8).length >= 4096)
            throw new IllegalArgumentException("路径过长。");
        return path;
    }

    static String parent(String path) {
        int separator = path.lastIndexOf('/');
        return separator <= 0 ? "/" : path.substring(0, separator);
    }

    static String name(String path) { return path.substring(path.lastIndexOf('/') + 1); }
}
