package org.windowsios.android;

import java.io.Closeable;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.security.GeneralSecurityException;
import java.util.Arrays;
import java.util.concurrent.atomic.AtomicBoolean;
import javax.crypto.Cipher;
import javax.crypto.spec.SecretKeySpec;

/** RFB over caller-owned streams. Use password authentication for TCP sockets. */
public final class RfbClient implements Closeable {
    public interface Listener {
        /** Runs on the reader thread. Pixels are opaque ARGB; copy before returning to retain them.
         * The complete framebuffer is valid, including after DesktopSize. May call close/input methods.
         * Caller may throttle further here; requests are limited to at most 30 per second. */
        void onFrame(int width, int height, int[] pixels);
    }

    private static final int MAX_SIDE = 8192, MAX_NAME = 4096, MAX_CUT_TEXT = 1024 * 1024;
    private static final long MAX_MEMORY = 128L * 1024 * 1024;
    private static final long FRAME_NANOS = 33333334L;
    private final DataInputStream input;
    private final DataOutputStream output;
    private final Listener listener;
    private final byte[] authenticationKey;
    private final Object outputLock = new Object(), pauseLock = new Object();
    private final AtomicBoolean closed = new AtomicBoolean(), started = new AtomicBoolean();
    private final byte[] row = new byte[MAX_SIDE * 4];
    private volatile boolean ready;
    private volatile int width, height;
    private int[] pixels;

    /** NoAuth mode for caller-owned app-private connections. */
    public RfbClient(InputStream input, OutputStream output, Listener listener) {
        this(input, output, listener, null);
    }

    /** A non-null password requires VNC authentication, with no NoAuth fallback.
     * Passwords must contain 1..8 printable ASCII characters; null selects NoAuth mode. */
    public RfbClient(InputStream input, OutputStream output, Listener listener, String password) {
        if (input == null || output == null || listener == null) throw new NullPointerException();
        byte[] key = null;
        if (password != null) {
            if (password.length() < 1 || password.length() > 8)
                throw new IllegalArgumentException("VNC password must contain 1..8 printable ASCII characters");
            key = new byte[8];
            for (int i = 0; i < password.length(); i++) {
                char c = password.charAt(i);
                if (c < 0x20 || c > 0x7e)
                    throw new IllegalArgumentException("VNC password must contain 1..8 printable ASCII characters");
                key[i] = (byte) (Integer.reverse(c) >>> 24);
            }
        }
        this.input = new DataInputStream(input);
        this.output = new DataOutputStream(output);
        this.listener = listener;
        this.authenticationKey = key;
    }

    /** Blocking, one-shot reader loop. Start on a worker. EOF/protocol errors propagate; closes both
     * streams on exit. Explicit close is normal termination. Supplied streams must unblock on close
     * (as socket streams do); the caller owns closing the socket as well if its wrapper requires it. */
    public void run() throws IOException {
        if (!started.compareAndSet(false, true)) throw new IllegalStateException("Already started");
        try {
            if (closed.get()) return;
            handshake();
            request(false);
            long requested = System.nanoTime();
            while (!closed.get()) {
                int type = input.readUnsignedByte();
                if (type == 0) {
                    update();
                    if (closed.get()) break;
                    listener.onFrame(width, height, pixels);
                    throttle(requested);
                    if (closed.get()) break;
                    request(true);
                    requested = System.nanoTime();
                } else if (type == 2) {
                    // Bell has no payload; no UI/audio dependency here.
                } else if (type == 3) {
                    skip(3);
                    long length = unsignedInt();
                    if (length > MAX_CUT_TEXT) throw protocol("Cut text exceeds limit");
                    skip((int) length);
                } else throw protocol("Unsupported server message " + type);
            }
        } catch (IOException error) {
            if (!closed.get()) throw error;
        } finally {
            close();
        }
    }

    private void handshake() throws IOException {
        byte[] banner = new byte[12];
        input.readFully(banner);
        String version = new String(banner, StandardCharsets.US_ASCII);
        int minor;
        if (version.equals("RFB 003.008\n")) minor = 8;
        else if (version.equals("RFB 003.007\n")) minor = 7;
        else if (version.equals("RFB 003.003\n")) minor = 3;
        else throw protocol("Unsupported RFB version");
        synchronized (outputLock) { ensureOpen(); output.write(banner); output.flush(); }
        int requiredSecurity = authenticationKey == null ? 1 : 2;
        if (minor == 3) {
            long security = unsignedInt();
            if (security == 0) { reason(); throw protocol("Server rejected connection"); }
            if (security != requiredSecurity) throw securityUnavailable();
        } else {
            int count = input.readUnsignedByte();
            if (count == 0) { reason(); throw protocol("Server rejected connection"); }
            boolean offered = false;
            for (int i = 0; i < count; i++) offered |= input.readUnsignedByte() == requiredSecurity;
            if (!offered) throw securityUnavailable();
            synchronized (outputLock) { ensureOpen(); output.writeByte(requiredSecurity); output.flush(); }
        }
        if (requiredSecurity == 2) authenticate();
        // VNC auth always has SecurityResult. NoAuth has it only in RFB 3.8.
        if ((requiredSecurity == 2 || minor == 8) && unsignedInt() != 0) {
            if (minor == 8) reason();
            throw protocol("Security negotiation failed");
        }
        synchronized (outputLock) { ensureOpen(); output.writeByte(1); output.flush(); }
        int w = input.readUnsignedShort(), h = input.readUnsignedShort();
        skip(16); // Server's default format is superseded by SetPixelFormat.
        long nameLength = unsignedInt();
        if (nameLength > MAX_NAME) throw protocol("Server name exceeds limit");
        skip((int) nameLength);
        resize(w, h);
        synchronized (outputLock) {
            ensureOpen();
            output.writeByte(0); output.write(new byte[3]);
            output.writeByte(32); output.writeByte(24); output.writeByte(0); output.writeByte(1);
            output.writeShort(255); output.writeShort(255); output.writeShort(255);
            output.writeByte(16); output.writeByte(8); output.writeByte(0); output.write(new byte[3]);
            output.writeByte(2); output.writeByte(0); output.writeShort(3);
            output.writeInt(0); output.writeInt(1); output.writeInt(-223);
            output.flush();
            ready = true;
        }
    }

    private IOException securityUnavailable() {
        return protocol(authenticationKey == null ? "Only local NoAuth is supported"
            : "Server did not offer required VNC authentication");
    }

    private void authenticate() throws IOException {
        byte[] challenge = new byte[16];
        byte[] response = null;
        try {
            input.readFully(challenge);
            Cipher cipher = Cipher.getInstance("DES/ECB/NoPadding");
            cipher.init(Cipher.ENCRYPT_MODE, new SecretKeySpec(authenticationKey, "DES"));
            response = cipher.doFinal(challenge);
            synchronized (outputLock) { ensureOpen(); output.write(response); output.flush(); }
        } catch (GeneralSecurityException error) {
            throw new IOException("RFB: VNC authentication cryptography failed", error);
        } finally {
            Arrays.fill(challenge, (byte) 0);
            if (response != null) Arrays.fill(response, (byte) 0);
            Arrays.fill(authenticationKey, (byte) 0);
        }
    }

    private void reason() throws IOException {
        long length = unsignedInt();
        if (length > MAX_NAME) throw protocol("Failure reason exceeds limit");
        skip((int) length); // Do not surface server-controlled text.
    }

    private void update() throws IOException {
        input.readUnsignedByte();
        int rectangles = input.readUnsignedShort();
        for (int i = 0; i < rectangles; i++) {
            int x = input.readUnsignedShort(), y = input.readUnsignedShort();
            int w = input.readUnsignedShort(), h = input.readUnsignedShort();
            int encoding = input.readInt();
            if (encoding == -223) {
                if (x != 0 || y != 0) throw protocol("Invalid DesktopSize origin");
                resize(w, h);
            } else if (encoding == 0) {
                bounds(x, y, w, h);
                for (int dy = 0; dy < h; dy++) {
                    input.readFully(row, 0, w * 4);
                    int offset = (y + dy) * width + x;
                    for (int dx = 0; dx < w; dx++) {
                        int p = dx * 4;
                        pixels[offset + dx] = 0xff000000 | (row[p] & 255)
                            | ((row[p + 1] & 255) << 8) | ((row[p + 2] & 255) << 16);
                    }
                }
            } else if (encoding == 1) {
                bounds(x, y, w, h);
                int sourceX = input.readUnsignedShort(), sourceY = input.readUnsignedShort();
                bounds(sourceX, sourceY, w, h);
                // arraycopy handles horizontal overlap; bottom-up handles downward vertical overlap.
                for (int n = 0; n < h; n++) {
                    int dy = y > sourceY ? h - 1 - n : n;
                    System.arraycopy(pixels, (sourceY + dy) * width + sourceX,
                        pixels, (y + dy) * width + x, w);
                }
            } else throw protocol("Unsupported rectangle encoding " + encoding);
        }
    }

    private void resize(int w, int h) throws IOException {
        long count = (long) w * h;
        if (w < 1 || h < 1 || w > MAX_SIDE || h > MAX_SIDE || count * 4 + row.length > MAX_MEMORY)
            throw protocol("Framebuffer exceeds bounds or 128 MiB memory limit");
        // Drop our old reference before allocation; only one framebuffer and one scanline are retained.
        pixels = null;
        pixels = new int[(int) count];
        java.util.Arrays.fill(pixels, 0xff000000);
        width = w; height = h;
    }

    private void bounds(int x, int y, int w, int h) throws IOException {
        if (x > width || y > height || w > width - x || h > height - y)
            throw protocol("Rectangle outside framebuffer");
    }

    private void request(boolean incremental) throws IOException {
        synchronized (outputLock) {
            ensureOpen();
            output.writeByte(3); output.writeByte(incremental ? 1 : 0);
            output.writeShort(0); output.writeShort(0); output.writeShort(width); output.writeShort(height);
            output.flush();
        }
    }

    /** Coordinates must be unsigned 16-bit; buttons uses the RFB bit mask (left=1, middle=2, right=4). */
    public void sendPointer(int x, int y, int buttons) throws IOException {
        if (x < 0 || y < 0 || x > 65535 || y > 65535 || buttons < 0 || buttons > 255)
            throw new IllegalArgumentException("Invalid pointer event");
        synchronized (outputLock) {
            ensureReady();
            output.writeByte(5); output.writeByte(buttons); output.writeShort(x); output.writeShort(y);
            output.flush();
        }
    }

    /** keysym is an X11/RFB keysym, including 0x01000000 | Unicode codepoint. */
    public void sendKey(int keysym, boolean down) throws IOException {
        synchronized (outputLock) { ensureReady(); key(keysym, down); output.flush(); }
    }

    /** Sends press/release pairs; Latin-1 uses direct keysyms, other scalars use Unicode RFB. */
    public void sendText(String text) throws IOException {
        if (text == null) throw new NullPointerException("text");
        // Validate before sending any part of malformed UTF-16.
        for (int i = 0; i < text.length(); i++) {
            char c = text.charAt(i);
            if (Character.isHighSurrogate(c)) {
                if (++i >= text.length() || !Character.isLowSurrogate(text.charAt(i)))
                    throw new IllegalArgumentException("Unpaired surrogate");
            } else if (Character.isLowSurrogate(c)) throw new IllegalArgumentException("Unpaired surrogate");
        }
        synchronized (outputLock) {
            ensureReady();
            for (int i = 0; i < text.length();) {
                int cp = text.codePointAt(i); i += Character.charCount(cp);
                int keysym = cp <= 255 ? cp : 0x01000000 | cp;
                if (cp == '\n' || cp == '\r') keysym = 0xff0d;
                else if (cp == '\t') keysym = 0xff09;
                else if (cp == '\b') keysym = 0xff08;
                key(keysym, true); key(keysym, false);
            }
            output.flush();
        }
    }

    private void key(int keysym, boolean down) throws IOException {
        output.writeByte(4); output.writeByte(down ? 1 : 0); output.writeShort(0); output.writeInt(keysym);
    }
    private void ensureOpen() throws IOException { if (closed.get()) throw new IOException("RFB closed"); }
    private void ensureReady() throws IOException { ensureOpen(); if (!ready) throw new IOException("RFB not ready"); }
    private long unsignedInt() throws IOException { return input.readInt() & 0xffffffffL; }
    private void skip(int count) throws IOException {
        while (count > 0) {
            int n = input.read(row, 0, Math.min(count, row.length));
            if (n < 0) throw new EOFException("Truncated RFB payload");
            if (n == 0) { input.readUnsignedByte(); n = 1; }
            count -= n;
        }
    }
    private static IOException protocol(String message) { return new IOException("RFB: " + message); }
    private void throttle(long requested) throws IOException {
        synchronized (pauseLock) {
            while (!closed.get()) {
                long remaining = FRAME_NANOS - (System.nanoTime() - requested);
                if (remaining <= 0) return;
                try { pauseLock.wait(Math.min(33, Math.max(1, remaining / 1000000))); }
                catch (InterruptedException interrupted) {
                    Thread.currentThread().interrupt();
                    throw new IOException("RFB reader interrupted", interrupted);
                }
            }
        }
    }

    /** Does not acquire outputLock: closing must interrupt a writer blocked in a socket write. */
    @Override public void close() {
        if (!closed.compareAndSet(false, true)) return;
        ready = false;
        synchronized (pauseLock) { pauseLock.notifyAll(); }
        try { input.close(); } catch (IOException ignored) { }
        try { output.close(); } catch (IOException ignored) { }
    }
}
