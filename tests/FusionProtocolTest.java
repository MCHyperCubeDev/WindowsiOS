package org.windowsios.android;

import java.io.*;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;

public final class FusionProtocolTest {
    private static void check(boolean condition) { if (!condition) throw new AssertionError(); }
    private static void rejects(byte[] bytes) throws Exception {
        try {
            FusionProtocol.read(new DataInputStream(new ByteArrayInputStream(bytes)));
            throw new AssertionError("Accepted malformed frame");
        } catch (IOException expected) {}
    }
    public static void main(String[] args) throws Exception {
        String unicode = "{\"title\":\"中文 😀\\n\",\"protocolVersion\":1}";
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        FusionProtocol.write(new DataOutputStream(bytes), unicode);
        check(new DataInputStream(new ByteArrayInputStream(bytes.toByteArray())).readInt() ==
            unicode.getBytes(StandardCharsets.UTF_8).length);
        check(FusionProtocol.read(new DataInputStream(new ByteArrayInputStream(bytes.toByteArray()))).equals(unicode));
        rejects(new byte[]{0, 0, 0, 0});
        rejects(new byte[]{-1, -1, -1, -1});
        rejects(new byte[]{0, 4, 0, 1});
        rejects(new byte[]{0, 0, 0, 2, (byte)0xc3, (byte)0x28});
        rejects(Arrays.copyOf(bytes.toByteArray(), bytes.size() - 1));
        byte[] exact = new byte[FusionProtocol.MAX_PACKET]; Arrays.fill(exact, (byte)'x');
        bytes.reset();
        FusionProtocol.write(new DataOutputStream(bytes), new String(exact, StandardCharsets.US_ASCII));
        check(FusionProtocol.read(new DataInputStream(new ByteArrayInputStream(bytes.toByteArray()))).length() == exact.length);
        System.out.println("PASS: framing, UTF-8/Unicode, exact bound, oversize, negative/empty length and truncation");
    }
}
