package org.windowsios.android;

final class HidText {
    static int[] encode(String text) {
        int[] keys = new int[text.length()];
        for (int index = 0; index < text.length(); index++) {
            keys[index] = encode(text.charAt(index));
            if (keys[index] == 0)
                throw new IllegalArgumentException("仅支持英文字母、数字、美式键盘符号、制表符和回车。" +
                    "输入中文时，请先启用虚拟机内的中文输入法，再发送拼音。");
        }
        return keys;
    }

    // shortcut: US HID layout only; arbitrary Unicode needs a guest text/clipboard channel.
    private static int encode(char character) {
        if (character >= 'a' && character <= 'z') return 4 + character - 'a';
        if (character >= 'A' && character <= 'Z') return 0x100 | (4 + character - 'A');
        if (character >= '1' && character <= '9') return 0x1e + character - '1';
        if (character == '0') return 0x27;
        if (character == '\n' || character == '\r') return 0x28;
        if (character == '\t') return 0x2b;
        if (character == ' ') return 0x2c;
        String plain = "-=[]\\;'`,./";
        int index = plain.indexOf(character);
        int[] usages = {0x2d, 0x2e, 0x2f, 0x30, 0x31, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38};
        if (index >= 0) return usages[index];
        index = "_+{}|:\"~<>?".indexOf(character);
        if (index >= 0) return 0x100 | usages[index];
        index = "!@#$%^&*()".indexOf(character);
        if (index >= 0) return 0x100 | (index == 9 ? 0x27 : 0x1e + index);
        return 0;
    }
}
