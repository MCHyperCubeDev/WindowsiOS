package org.windowsios.android;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

/** Host-only protocol transcripts; run with java -ea org.windowsios.android.RfbClientTest. */
public final class RfbClientTest {
    private static int checks;
    private static void check(boolean ok, String message) {
        checks++;
        if (!ok) throw new AssertionError(message);
    }
    private static final class ChunkedInput extends InputStream {
        private final ByteArrayInputStream delegate;
        ChunkedInput(byte[] data) { delegate = new ByteArrayInputStream(data); }
        @Override public int read() { return delegate.read(); }
        @Override public int read(byte[] b, int off, int len) {
            return delegate.read(b, off, Math.min(len, 2));
        }
    }
    private static final class Bytes {
        final ByteArrayOutputStream out = new ByteArrayOutputStream();
        Bytes ascii(String value) { return put(value.getBytes(StandardCharsets.US_ASCII)); }
        Bytes put(byte[] value) { out.write(value, 0, value.length); return this; }
        Bytes u8(int value) { out.write(value & 255); return this; }
        Bytes u16(int value) { return u8(value >>> 8).u8(value); }
        Bytes i32(int value) { return u8(value >>> 24).u8(value >>> 16).u8(value >>> 8).u8(value); }
        byte[] bytes() { return out.toByteArray(); }
    }
    private static void serverInit(Bytes b, int w, int h) {
        b.u16(w).u16(h).put(new byte[16]).i32(7).ascii("fixture");
    }
    private static Bytes handshake(int minor, int w, int h) {
        Bytes b = new Bytes().ascii(String.format(java.util.Locale.ROOT, "RFB 003.%03d\n", minor));
        if (minor == 3) b.i32(1);
        else {
            b.u8(2).u8(2).u8(1); // also offer unsupported VNC auth; select NoAuth.
            if (minor == 8) b.i32(0);
        }
        serverInit(b, w, h);
        return b;
    }
    private static void update(Bytes b, int count) { b.u8(0).u8(0).u16(count); }
    private static void rect(Bytes b, int x, int y, int w, int h, int encoding) {
        b.u16(x).u16(y).u16(w).u16(h).i32(encoding);
    }
    private static void raw(Bytes b, int... colors) {
        for (int rgb : colors) b.u8(rgb).u8(rgb >>> 8).u8(rgb >>> 16).u8(0x7f);
    }
    private static void expectFailure(byte[] data, String message) throws Exception {
        try {
            new RfbClient(new ChunkedInput(data), new ByteArrayOutputStream(), (w, h, p) -> { }).run();
            throw new AssertionError("Accepted malformed transcript: " + message);
        } catch (IOException expected) {
            check(message == null || expected.getMessage() != null && expected.getMessage().contains(message),
                "Expected " + message + ", got " + expected);
        }
    }
    private static void versionsAndPackets() throws Exception {
        for (int minor : new int[]{3, 7, 8}) {
            Bytes b = handshake(minor, 2, 1);
            update(b, 1); rect(b, 0, 0, 2, 1, 0); raw(b, 0x123456, 0xff8040);
            ByteArrayOutputStream sent = new ByteArrayOutputStream();
            final RfbClient[] ref = new RfbClient[1];
            ref[0] = new RfbClient(new ChunkedInput(b.bytes()), sent, (w, h, p) -> {
                check(w == 2 && h == 1 && Arrays.equals(p, new int[]{0xff123456, 0xffff8040}), "RAW BGR and opaque alpha");
                try {
                    ref[0].sendPointer(258, 513, 5);
                    ref[0].sendKey(0xff0d, true);
                    ref[0].sendText("Aé中😀\n\t\b");
                    int length = sent.size();
                    try { ref[0].sendText("a\ud800"); throw new AssertionError("Invalid UTF-16 accepted"); }
                    catch (IllegalArgumentException expected) { check(sent.size() == length, "Invalid text emitted partial input"); }
                    ref[0].close();
                } catch (IOException error) { throw new AssertionError(error); }
            });
            ref[0].run();
            Bytes expected = new Bytes().ascii(String.format(java.util.Locale.ROOT, "RFB 003.%03d\n", minor));
            if (minor != 3) expected.u8(1);
            expected.u8(1); // shared ClientInit
            expected.u8(0).put(new byte[3]).u8(32).u8(24).u8(0).u8(1)
                .u16(255).u16(255).u16(255).u8(16).u8(8).u8(0).put(new byte[3]);
            expected.u8(2).u8(0).u16(3).i32(0).i32(1).i32(-223);
            expected.u8(3).u8(0).u16(0).u16(0).u16(2).u16(1);
            expected.u8(5).u8(5).u16(258).u16(513);
            key(expected, 0xff0d, true);
            for (int keysym : new int[]{65, 233, 0x01004e2d, 0x0101f600, 0xff0d, 0xff09, 0xff08}) {
                key(expected, keysym, true); key(expected, keysym, false);
            }
            check(Arrays.equals(sent.toByteArray(), expected.bytes()), "Exact version/security/format/encodings/input packets for 3." + minor);
            try { ref[0].sendKey(65, false); throw new AssertionError("Input after close"); }
            catch (IOException expectedClosed) { checks++; }
        }
    }
    private static void key(Bytes b, int keysym, boolean down) { b.u8(4).u8(down ? 1 : 0).u16(0).i32(keysym); }

    private static byte[] hex(String value) {
        byte[] result = new byte[value.length() / 2];
        for (int i = 0; i < result.length; i++)
            result[i] = (byte) Integer.parseInt(value.substring(i * 2, i * 2 + 2), 16);
        return result;
    }
    private static Bytes authOffer(int minor) {
        Bytes b = new Bytes().ascii(String.format(java.util.Locale.ROOT, "RFB 003.%03d\n", minor));
        if (minor == 3) b.i32(2);
        else b.u8(3).u8(1).u8(99).u8(2); // Prefer configured auth even when NoAuth comes first.
        return b;
    }
    private static void expectAuthFailure(byte[] data, String message) throws Exception {
        ByteArrayOutputStream sent = new ByteArrayOutputStream();
        try {
            new RfbClient(new ChunkedInput(data), sent, (w, h, p) -> {
                throw new AssertionError("Frame delivered before successful authentication");
            }, "password").run();
            throw new AssertionError("Accepted invalid authentication transcript");
        } catch (IOException expected) {
            check(expected.getMessage() != null && expected.getMessage().contains(message),
                "Authentication failure expected " + message + ", got " + expected);
            check(sent.size() <= 29, "Failed authentication never sends ClientInit");
            check(!expected.toString().contains("password"), "Authentication error excludes credential");
        }
    }
    private static void vncAuthentication() throws Exception {
        byte[] challenge = hex("000102030405060708090a0b0c0d0e0f");
        // Independently generated with .NET DES ECB/None and literal reversed-bit keys:
        // password -> 0e86ceceeef64e26; A -> 8200000000000000.
        String[] passwords = {"password", "A"};
        String[] responses = {"b866924125c8eebb9debc1db61c538e2", "bdc4376ba162358dcedf195add92cc9d"};
        for (int minor : new int[]{3, 7, 8}) {
            for (int test = 0; test < passwords.length; test++) {
                Bytes b = authOffer(minor).put(challenge).i32(0);
                serverInit(b, 1, 1); update(b, 0);
                ByteArrayOutputStream sent = new ByteArrayOutputStream();
                final RfbClient[] ref = new RfbClient[1];
                ref[0] = new RfbClient(new ChunkedInput(b.bytes()), sent, (w, h, p) -> {
                    check(w == 1 && h == 1, "Authenticated framebuffer for 3." + minor);
                    ref[0].close();
                }, passwords[test]);
                ref[0].run();
                Bytes expected = new Bytes().ascii(String.format(java.util.Locale.ROOT, "RFB 003.%03d\n", minor));
                if (minor != 3) expected.u8(2);
                expected.put(hex(responses[test])).u8(1);
                expected.u8(0).put(new byte[3]).u8(32).u8(24).u8(0).u8(1)
                    .u16(255).u16(255).u16(255).u8(16).u8(8).u8(0).put(new byte[3]);
                expected.u8(2).u8(0).u16(3).i32(0).i32(1).i32(-223);
                expected.u8(3).u8(0).u16(0).u16(0).u16(1).u16(1);
                check(Arrays.equals(sent.toByteArray(), expected.bytes()),
                    "Exact VNC response, selection and initialization for 3." + minor + " vector " + test);
            }
            Bytes downgrade = new Bytes().ascii(String.format(java.util.Locale.ROOT, "RFB 003.%03d\n", minor));
            if (minor == 3) downgrade.i32(1); else downgrade.u8(1).u8(1);
            expectAuthFailure(downgrade.bytes(), "required VNC");
            for (int status : new int[]{1, 2, -1}) {
                Bytes failed = authOffer(minor).put(challenge).i32(status);
                if (minor == 8) failed.i32(3).ascii("bad");
                expectAuthFailure(failed.bytes(), "Security");
            }
            byte[] complete = authOffer(minor).put(challenge).i32(0).bytes();
            for (int length = 0; length < complete.length; length++) {
                try {
                    new RfbClient(new ChunkedInput(Arrays.copyOf(complete, length)),
                        new ByteArrayOutputStream(), (w, h, p) -> { }, "password").run();
                    throw new AssertionError("Accepted truncated authentication at " + length);
                } catch (EOFException expected) { checks++; }
            }
        }
        expectAuthFailure(authOffer(8).put(challenge).i32(1).i32(4097).bytes(), "reason exceeds");
        expectAuthFailure(authOffer(8).put(challenge).i32(1).i32(-1).bytes(), "reason exceeds");
        expectAuthFailure(authOffer(8).put(challenge).i32(1).i32(4).ascii("bad").bytes(), "Truncated");
        for (String invalid : new String[]{"", "123456789", "é", "中", "a\n", "\u007f", "\ud800", "\u0000"}) {
            ByteArrayOutputStream sent = new ByteArrayOutputStream();
            try {
                new RfbClient(new ByteArrayInputStream(new byte[0]), sent, (w, h, p) -> { }, invalid);
                throw new AssertionError("Invalid VNC credential accepted");
            } catch (IllegalArgumentException expected) {
                check(sent.size() == 0, "Invalid credential rejected before I/O");
            }
        }
        // All printable ASCII values, including the nonce alphabet '+/', are accepted.
        for (char c = 0x20; c <= 0x7e; c++)
            new RfbClient(new ByteArrayInputStream(new byte[0]), new ByteArrayOutputStream(),
                (w, h, p) -> { }, String.valueOf(c)).close();
        check(true, "Printable ASCII password domain");
    }

    private static void updatesAndOverlap() throws Exception {
        Bytes b = handshake(8, 3, 3);
        update(b, 1); rect(b, 0, 0, 3, 3, 0); raw(b, 1, 2, 3, 4, 5, 6, 7, 8, 9);
        update(b, 1); rect(b, 0, 1, 3, 2, 1); b.u16(0).u16(0); // down overlapping
        update(b, 1); rect(b, 0, 0, 3, 2, 1); b.u16(0).u16(1); // up overlapping
        update(b, 1); rect(b, 1, 0, 2, 1, 1); b.u16(0).u16(0); // right overlapping
        update(b, 1); rect(b, 0, 0, 2, 1, 1); b.u16(1).u16(0); // left overlapping
        b.u8(2); // Bell; next message must remain aligned.
        b.u8(3).put(new byte[3]).i32(5).ascii("hello"); // discarded cut text
        update(b, 2); rect(b, 0, 0, 2, 1, -223); rect(b, 0, 0, 1, 1, 0); raw(b, 0xabcdef);
        List<int[]> frames = new ArrayList<int[]>();
        ByteArrayOutputStream sent = new ByteArrayOutputStream();
        final RfbClient[] ref = new RfbClient[1];
        ref[0] = new RfbClient(new ChunkedInput(b.bytes()), sent, (w, h, p) -> {
            frames.add(p.clone());
            if (frames.size() == 6) { check(w == 2 && h == 1, "DesktopSize dimensions"); ref[0].close(); }
        });
        ref[0].run();
        check(frames.size() == 6, "All six updates delivered");
        int[][] expected = {{1,2,3,4,5,6,7,8,9}, {1,2,3,1,2,3,4,5,6}, {1,2,3,4,5,6,4,5,6},
            {1,1,2,4,5,6,4,5,6}, {1,2,2,4,5,6,4,5,6}, {0xabcdef,0}};
        for (int i = 0; i < expected.length; i++) {
            for (int j = 0; j < expected[i].length; j++) expected[i][j] |= 0xff000000;
            check(Arrays.equals(frames.get(i), expected[i]), "CopyRect/resize pixels at frame " + i);
        }
        byte[] out = sent.toByteArray();
        // After handshake: 10-byte requests only. Initial full + one incremental per callback except close.
        int start = 12 + 1 + 1 + 20 + 16;
        check(out.length == start + 6 * 10, "One request per completed callback");
        for (int i = 0; i < 6; i++) check(out[start + i * 10] == 3 && out[start + i * 10 + 1] == (i == 0 ? 0 : 1), "Incremental request flag");
    }

    private static void malformedAndEof() throws Exception {
        expectFailure(new Bytes().ascii("RFB 004.008\n").bytes(), "version");
        expectFailure(new Bytes().ascii("RFB 003.003\n").i32(2).bytes(), "NoAuth");
        expectFailure(new Bytes().ascii("RFB 003.008\n").u8(1).u8(2).bytes(), "NoAuth");
        expectFailure(new Bytes().ascii("RFB 003.008\n").u8(0).i32(-1).bytes(), "reason");
        expectFailure(new Bytes().ascii("RFB 003.008\n").u8(1).u8(1).i32(1).i32(3).ascii("bad").bytes(), "Security");
        Bytes b = new Bytes().ascii("RFB 003.003\n").i32(1).u16(1).u16(1).put(new byte[16]).i32(-1);
        expectFailure(b.bytes(), "name");
        expectFailure(handshake(8, 8192, 8192).bytes(), "memory");
        expectFailure(handshake(8, 8193, 1).bytes(), "bounds");
        expectFailure(handshake(8, 0, 1).bytes(), "bounds");
        for (int encoding : new int[]{0, 1}) {
            b = handshake(8, 2, 2); update(b, 1); rect(b, 2, 0, 1, 1, encoding);
            expectFailure(b.bytes(), "outside");
        }
        b = handshake(8, 2, 2); update(b, 1); rect(b, 0, 0, 2, 2, 1); b.u16(65535).u16(0);
        expectFailure(b.bytes(), "outside");
        for (int[] size : new int[][]{{0,0,0,1}, {1,0,1,1}, {0,0,8192,8192}}) {
            b = handshake(8, 2, 2); update(b, 1); rect(b, size[0], size[1], size[2], size[3], -223);
            expectFailure(b.bytes(), "RFB:");
        }
        b = handshake(8, 2, 2); update(b, 1); rect(b, 0, 0, 1, 1, 99);
        expectFailure(b.bytes(), "encoding");
        b = handshake(8, 2, 2); b.u8(3).put(new byte[3]).i32(-1);
        expectFailure(b.bytes(), "Cut text");
        b = handshake(8, 2, 2); b.u8(1);
        expectFailure(b.bytes(), "message");
        b = handshake(8, 1, 1); update(b, 1); rect(b, 0, 0, 1, 1, 0); raw(b, 0xabcdef);
        byte[] full = b.bytes();
        // Every truncation across negotiation, ServerInit, rectangle header and pixel must report EOF.
        for (int length = 0; length < full.length; length++) {
            try {
                new RfbClient(new ChunkedInput(Arrays.copyOf(full, length)), new ByteArrayOutputStream(), (w, h, p) -> { }).run();
                throw new AssertionError("Truncated stream accepted at " + length);
            } catch (EOFException expected) { checks++; }
        }
    }

    private static void concurrentInput() throws Exception {
        Bytes b = handshake(8, 1, 1);
        update(b, 0);
        ByteArrayOutputStream sent = new ByteArrayOutputStream();
        AtomicReference<Throwable> failure = new AtomicReference<Throwable>();
        final RfbClient[] ref = new RfbClient[1];
        ref[0] = new RfbClient(new ChunkedInput(b.bytes()), sent, (w, h, p) -> {
            Thread keyboard = new Thread(() -> {
                try { for (int i = 0; i < 100; i++) ref[0].sendKey(0xff0d, true); }
                catch (Throwable error) { failure.set(error); }
            });
            Thread pointer = new Thread(() -> {
                try { for (int i = 0; i < 100; i++) ref[0].sendPointer(258, 513, 5); }
                catch (Throwable error) { failure.set(error); }
            });
            keyboard.start(); pointer.start();
            try { keyboard.join(2000); pointer.join(2000); }
            catch (InterruptedException error) { throw new AssertionError(error); }
            check(!keyboard.isAlive() && !pointer.isAlive() && failure.get() == null, "Concurrent input completed");
            ref[0].close();
        });
        ref[0].run();
        byte[] result = sent.toByteArray();
        int keys = 0, pointers = 0;
        for (int offset = 60; offset < result.length;) {
            Bytes expected = new Bytes();
            if (result[offset] == 4) { key(expected, 0xff0d, true); keys++; }
            else if (result[offset] == 5) { expected.u8(5).u8(5).u16(258).u16(513); pointers++; }
            else throw new AssertionError("Interleaved input packet at " + offset);
            byte[] packet = expected.bytes();
            check(offset + packet.length <= result.length && Arrays.equals(packet,
                Arrays.copyOfRange(result, offset, offset + packet.length)), "Atomic input packet");
            offset += packet.length;
        }
        check(keys == 100 && pointers == 100, "No concurrent messages lost");
    }

    private static final class BlockingInput extends InputStream {
        final CountDownLatch reading = new CountDownLatch(1);
        boolean closed;
        @Override public synchronized int read() throws IOException {
            reading.countDown();
            while (!closed) try { wait(); } catch (InterruptedException e) { throw new IOException(e); }
            throw new IOException("stream closed");
        }
        @Override public synchronized void close() { closed = true; notifyAll(); }
    }
    private static void lifecycle() throws Exception {
        BlockingInput blocking = new BlockingInput();
        AtomicReference<Throwable> failure = new AtomicReference<Throwable>();
        RfbClient client = new RfbClient(blocking, new ByteArrayOutputStream(), (w, h, p) -> { });
        Thread reader = new Thread(() -> { try { client.run(); } catch (Throwable error) { failure.set(error); } });
        reader.start(); check(blocking.reading.await(2, TimeUnit.SECONDS), "Reader entered stream");
        client.close(); client.close(); reader.join(2000);
        check(!reader.isAlive() && failure.get() == null, "close unblocks reader and is idempotent");
        try { client.run(); throw new AssertionError("Second run accepted"); }
        catch (IllegalStateException expected) { checks++; }

        final CountDownLatch writing = new CountDownLatch(1);
        OutputStream blockedOutput = new OutputStream() {
            boolean closed;
            @Override public synchronized void write(int value) throws IOException {
                writing.countDown();
                while (!closed) try { wait(); } catch (InterruptedException e) { throw new IOException(e); }
                throw new IOException("stream closed");
            }
            @Override public synchronized void close() { closed = true; notifyAll(); }
        };
        RfbClient blockedWriter = new RfbClient(new ChunkedInput(handshake(8, 1, 1).bytes()), blockedOutput, (w, h, p) -> { });
        Thread writer = new Thread(() -> { try { blockedWriter.run(); } catch (Throwable error) { failure.set(error); } });
        writer.start(); check(writing.await(2, TimeUnit.SECONDS), "Writer entered stream");
        blockedWriter.close(); writer.join(2000);
        check(!writer.isAlive() && failure.get() == null, "close avoids output lock deadlock");
    }

    public static void main(String[] args) throws Exception {
        versionsAndPackets(); updatesAndOverlap(); malformedAndEof(); concurrentInput(); lifecycle();
        check(checks == 322, "Original NoAuth regression checks preserved");
        vncAuthentication();
        System.out.println("RfbClientTest: " + checks + " checks passed");
    }
}
