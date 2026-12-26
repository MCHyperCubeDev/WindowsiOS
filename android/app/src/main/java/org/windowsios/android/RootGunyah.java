package org.windowsios.android;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/** Explicit, blocking probe; call on a worker only after a user requests root probing.
 * Success means the root helper created and closed an empty VM, not Windows support.
 */
final class RootGunyah {
    static final int OUTPUT_LIMIT = 8192;
    static final long COOLDOWN_MILLIS = 20000;
    private static final AtomicBoolean active = new AtomicBoolean();
    private static volatile long nextAllowed;
    private static volatile boolean coolingDown;
    private static final Pattern ERROR = Pattern.compile(
        "WIGUNYAH 1 ERROR uid=([0-9]{1,10}) stage=(root|open|create|arguments) errno=([0-9]{1,10})");

    enum State { AVAILABLE, REJECTED, INVALID_PROTOCOL, TIMEOUT, OUTPUT_LIMIT, BUSY }
    static final class Result {
        final State state;
        /** Null means no trustworthy helper protocol was received. */
        final Boolean rootGranted;
        /** Null if the su process had not exited when the deadline expired. */
        final Integer exitCode;
        final String stdout, stderr;
        Result(State state, Boolean rootGranted, Integer exitCode, String stdout, String stderr) {
            this.state = state; this.rootGranted = rootGranted; this.exitCode = exitCode;
            this.stdout = stdout; this.stderr = stderr;
        }
        boolean available() { return state == State.AVAILABLE; }
    }

    interface Launcher { Process start(String[] command) throws IOException; }

    static Result probe(File helper, long timeoutMillis) throws IOException, InterruptedException {
        return probe(helper, timeoutMillis, command -> new ProcessBuilder(command).start());
    }

    static String shellQuote(String value) {
        if (value.indexOf('\0') >= 0 || value.indexOf('\n') >= 0 || value.indexOf('\r') >= 0)
            throw new IllegalArgumentException("Invalid helper path");
        return "'" + value.replace("'", "'\\''") + "'";
    }

    static Result probe(File helper, long timeoutMillis, Launcher launcher)
            throws IOException, InterruptedException {
        if (helper == null || !helper.isAbsolute() || timeoutMillis < 1 || timeoutMillis > 300000)
            throw new IllegalArgumentException("Absolute helper path and timeout 1..300000 ms required");
        String command = "exec " + shellQuote(helper.getAbsolutePath()) + " --probe";
        if (Thread.interrupted()) throw new InterruptedException("Root probe cancelled before launch");
        if (!active.compareAndSet(false, true))
            return new Result(State.BUSY, null, null, "", "");
        boolean completed = false;
        try {
            if (coolingDown && System.nanoTime() - nextAllowed < 0) {
                completed = true;
                return new Result(State.BUSY, null, null, "", "");
            }
            coolingDown = false;
            Result result = perform(command, timeoutMillis, launcher);
            completed = result.state != State.TIMEOUT;
            return result;
        } finally {
            // A su daemon may outlive its Process. Give the helper's 15-second
            // alarm time to fire; a delayed helper must reject the closed stdin lease.
            if (!completed) {
                nextAllowed = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(COOLDOWN_MILLIS);
                coolingDown = true;
            }
            active.set(false);
        }
    }

    private static Result perform(String command, long timeoutMillis, Launcher launcher)
            throws IOException, InterruptedException {
        // No invocation occurs during class loading or settings parsing.
        long deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeoutMillis);
        Process process = launcher.start(new String[]{"su", "-c", command});
        Drain out = new Drain(process.getInputStream()), err = new Drain(process.getErrorStream());
        out.start("Gunyah-probe-out"); err.start("Gunyah-probe-err");
        try {
            // One-byte lease, kept open through the entire probe. The helper must
            // check HUP as well as this byte before creating a VM (late root grants).
            process.getOutputStream().write(0x47);
            process.getOutputStream().flush();
            boolean exited = process.waitFor(remaining(deadline), TimeUnit.NANOSECONDS);
            boolean drained = exited && out.await(deadline) && err.await(deadline);
            Integer exit = exited ? process.exitValue() : null;
            if (!drained) return new Result(State.TIMEOUT, null, exit, out.text(), err.text());
            if (out.overflow || err.overflow)
                return new Result(State.OUTPUT_LIMIT, null, exit, out.text(), err.text());
            if (out.failure != null || err.failure != null)
                return new Result(State.INVALID_PROTOCOL, null, exit, out.text(), err.text());
            return parse(exit, out.text(), err.text());
        } finally {
            // Revoke the lease before destroying su. Future --run needs an ongoing
            // IPC lease; this probe also relies on the helper's own 15-second alarm.
            close(process.getOutputStream());
            // A daemonized descendant can retain the pipe. Some Java runtimes block
            // destroy()/close() behind a pending read; lease revocation is immediate,
            // while process/reader cleanup must not extend the caller's deadline.
            Thread cleanup = new Thread(() -> {
                process.destroy();
                if (process.isAlive()) process.destroyForcibly();
                close(process.getInputStream()); close(process.getErrorStream());
                close(process.getOutputStream());
            }, "Gunyah-probe-cleanup");
            cleanup.setDaemon(true);
            cleanup.start();
        }
    }

    private static long remaining(long deadline) { return Math.max(0, deadline - System.nanoTime()); }
    private static void close(java.io.Closeable stream) {
        try { stream.close(); } catch (IOException ignored) { }
    }
    private static Result parse(int exit, String stdout, String stderr) {
        // Accept exactly one ASCII protocol line, with an optional terminal LF/CRLF.
        String line = stdout.endsWith("\r\n") ? stdout.substring(0, stdout.length() - 2) :
            stdout.endsWith("\n") ? stdout.substring(0, stdout.length() - 1) : stdout;
        if (line.equals("WIGUNYAH 1 OK uid=0 create=1") && exit == 0)
            return new Result(State.AVAILABLE, true, exit, stdout, stderr);
        Matcher match = ERROR.matcher(line);
        if (match.matches()) {
            long uid = Long.parseLong(match.group(1));
            long errno = Long.parseLong(match.group(3));
            String stage = match.group(2);
            if (uid <= 0xffffffffL && errno <= Integer.MAX_VALUE && exit != 0 &&
                    (stage.equals("root") ? uid != 0 : uid == 0))
                return new Result(State.REJECTED, uid == 0, exit, stdout, stderr);
        }
        return new Result(State.INVALID_PROTOCOL, null, exit, stdout, stderr);
    }

    private static final class Drain implements Runnable {
        final InputStream stream;
        final ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        final CountDownLatch done = new CountDownLatch(1);
        volatile boolean overflow;
        volatile IOException failure;
        Drain(InputStream stream) { this.stream = stream; }
        void start(String name) { Thread t = new Thread(this, name); t.setDaemon(true); t.start(); }
        boolean await(long deadline) throws InterruptedException {
            return done.await(remaining(deadline), TimeUnit.NANOSECONDS);
        }
        synchronized String text() { return new String(bytes.toByteArray(), StandardCharsets.UTF_8); }
        public void run() {
            try {
                byte[] buffer = new byte[1024];
                int count;
                while ((count = stream.read(buffer)) != -1) {
                    synchronized (this) {
                        int keep = Math.min(count, OUTPUT_LIMIT - bytes.size());
                        bytes.write(buffer, 0, keep);
                        if (keep != count) overflow = true;
                    }
                }
            } catch (IOException exception) { failure = exception; }
            finally { done.countDown(); }
        }
    }
}
