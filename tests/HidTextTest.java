package org.windowsios.android;

public final class HidTextTest {
    public static void main(String[] arguments) {
        for (int index = 0; index < 26; index++) {
            expect((char)('a' + index), 4 + index);
            expect((char)('A' + index), 0x100 | (4 + index));
        }
        String plain = "1234567890-=[]\\;'`,./";
        String shifted = "!@#$%^&*()_+{}|:\"~<>?";
        int[] usages = {0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
            0x2d, 0x2e, 0x2f, 0x30, 0x31, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38};
        for (int index = 0; index < usages.length; index++) {
            expect(plain.charAt(index), usages[index]);
            expect(shifted.charAt(index), 0x100 | usages[index]);
        }
        expect(' ', 0x2c);
        expect('\t', 0x2b);
        expect('\n', 0x28);
        expect('\r', 0x28);
        assert HidText.encode("").length == 0;
        assert HidText.encode("Hello, VM!\n").length == 11;
        reject("abc中文");
        reject("\ud83d\ude00");
        reject("café");
        reject("\u0000");
        reject("\u007f");
        System.out.println("PASS: all 95 printable ASCII characters, whitespace, batches and Unicode rejection");
    }

    private static void expect(char character, int expected) {
        assert HidText.encode(String.valueOf(character))[0] == expected : "Character " + (int)character;
    }

    private static void reject(String text) {
        try {
            HidText.encode(text);
            throw new AssertionError("Unsupported text accepted");
        } catch (IllegalArgumentException expected) {
            assert !expected.getMessage().isEmpty();
        }
    }
}
