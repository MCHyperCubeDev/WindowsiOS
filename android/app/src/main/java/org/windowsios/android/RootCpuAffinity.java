package org.windowsios.android;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.HashSet;
import java.util.Set;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/** Explicit worker-only host vCPU affinity operation. No work runs at class loading. */
public final class RootCpuAffinity {
    public static final int STDOUT_LIMIT = 524288, STDERR_LIMIT = 8192, MAX_THREADS = 64;
    public static final long COOLDOWN_MILLIS = 20000;
    private static final AtomicBoolean active = new AtomicBoolean();
    private static volatile long nextAllowed;
    private static volatile boolean coolingDown;
    private static final Pattern THREAD = Pattern.compile("WIAFFINITY 1 THREAD tid=([0-9]+) cpus=([0-9,-]+) exact=([01])");
    private static final Pattern DONE = Pattern.compile("WIAFFINITY 1 DONE count=([0-9]+)");
    private static final Pattern ERROR = Pattern.compile("WIAFFINITY 1 ERROR stage=([A-Za-z0-9_]+) errno=([0-9]+) tid=([0-9]+)");
    private RootCpuAffinity() { }

    public enum State { APPLIED, REJECTED, CLIPPED, INVALID_PROTOCOL, TIMEOUT, OUTPUT_LIMIT, BUSY }
    public static final class Result {
        public final boolean success;
        public final State state;
        public final String output, error, stdout, stderr;
        public final Integer exitCode;
        Result(State state, Integer exitCode, String stdout, String stderr, String error) {
            this.success = state == State.APPLIED; this.state = state; this.exitCode = exitCode;
            this.output = stdout; this.stdout = stdout; this.stderr = stderr; this.error = error;
        }
    }
    interface Launcher { Process start(String[] command) throws IOException; }

    public static Result apply(File helper, int pid, int uid, long processStart, int[] tids,
            long[] threadStarts, String cpus, long timeoutMillis) throws IOException, InterruptedException {
        return apply(helper, pid, uid, processStart, tids, threadStarts, cpus, timeoutMillis,
            command -> new ProcessBuilder(command).start());
    }

    static Result apply(File helper, int pid, int uid, long processStart, int[] tids,
            long[] threadStarts, String cpus, long timeoutMillis, Launcher launcher)
            throws IOException, InterruptedException {
        if (helper == null || !helper.isAbsolute() || pid <= 0 || uid < 0 || processStart <= 0 ||
                tids == null || threadStarts == null || tids.length == 0 || tids.length > MAX_THREADS ||
                tids.length != threadStarts.length || timeoutMillis < 1 || timeoutMillis > 300000)
            throw new IllegalArgumentException("Invalid affinity arguments");
        String normalized = CpuAffinity.normalized(cpus);
        if (normalized.isEmpty()) throw new IllegalArgumentException("Explicit CPU selection required");
        Set<Integer> requested = new HashSet<>();
        StringBuilder command = new StringBuilder("exec ").append(RootGunyah.shellQuote(helper.getAbsolutePath()))
            .append(" --pid ").append(pid).append(" --uid ").append(uid).append(" --start ").append(processStart)
            .append(" --cpus ").append(RootGunyah.shellQuote(normalized));
        for (int i = 0; i < tids.length; i++) {
            if (tids[i] <= 0 || threadStarts[i] <= 0 || !requested.add(tids[i]))
                throw new IllegalArgumentException("Unique positive thread identities required");
            command.append(" --thread ").append(tids[i]).append(':').append(threadStarts[i]);
        }
        if (Thread.interrupted()) throw new InterruptedException("Affinity cancelled before launch");
        if (!active.compareAndSet(false, true)) return result(State.BUSY, null, "", "", "Affinity operation busy");
        boolean completed = false;
        try {
            if (coolingDown && System.nanoTime() - nextAllowed < 0) {
                completed = true;
                return result(State.BUSY, null, "", "", "Affinity cancellation cooldown");
            }
            coolingDown = false;
            Result result = perform(command.toString(), requested, normalized, timeoutMillis, launcher);
            completed = result.state != State.TIMEOUT;
            return result;
        } finally {
            if (!completed) {
                nextAllowed = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(COOLDOWN_MILLIS);
                coolingDown = true;
            }
            active.set(false);
        }
    }

    private static Result perform(String command, Set<Integer> requested, String cpus,
            long timeoutMillis, Launcher launcher) throws IOException, InterruptedException {
        long deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeoutMillis);
        Process process = launcher.start(new String[]{"su", "-c", command});
        Drain out = new Drain(process.getInputStream(), STDOUT_LIMIT), err = new Drain(process.getErrorStream(), STDERR_LIMIT);
        out.start("Affinity-out"); err.start("Affinity-err");
        try {
            process.getOutputStream().write('G'); process.getOutputStream().flush();
            boolean exited = process.waitFor(remaining(deadline), TimeUnit.NANOSECONDS);
            Integer exit = exited ? process.exitValue() : null;
            if (!(exited && out.await(deadline) && err.await(deadline)))
                return result(State.TIMEOUT, exit, out.text(), err.text(), "Affinity operation timed out");
            if (out.overflow || err.overflow)
                return result(State.OUTPUT_LIMIT, exit, out.text(), err.text(), "Helper output limit exceeded");
            if (out.failure != null || err.failure != null)
                return result(State.INVALID_PROTOCOL, exit, out.text(), err.text(), "Helper stream read failed");
            return parse(exit, out.text(), err.text(), requested, cpus);
        } finally {
            close(process.getOutputStream());
            Thread cleanup = new Thread(() -> {
                process.destroy();
                if (process.isAlive()) process.destroyForcibly();
                close(process.getInputStream()); close(process.getErrorStream()); close(process.getOutputStream());
            }, "Affinity-cleanup");
            cleanup.setDaemon(true); cleanup.start();
        }
    }

    private static Result parse(int exit, String stdout, String stderr, Set<Integer> requested, String cpus) {
        Set<Integer> seen = new HashSet<>();
        boolean done = false, clipped = false, rejected = false;
        String helperError = "";
        String text = stdout.endsWith("\n") ? stdout.substring(0, stdout.length() - 1) : stdout;
        try {
            for (String raw : text.split("\n", -1)) {
                String line = raw.endsWith("\r") ? raw.substring(0, raw.length() - 1) : raw;
                if (line.length() > 8192 || done || rejected) throw new IllegalArgumentException();
                Matcher thread = THREAD.matcher(line), finish = DONE.matcher(line), error = ERROR.matcher(line);
                if (thread.matches()) {
                    int tid = positiveInt(thread.group(1));
                    String actual = thread.group(2);
                    if (!requested.contains(tid) || !seen.add(tid) ||
                            !CpuAffinity.normalized(actual).equals(actual)) throw new IllegalArgumentException();
                    boolean exact = thread.group(3).equals("1");
                    if (exact != actual.equals(cpus)) throw new IllegalArgumentException();
                    clipped |= !exact;
                } else if (finish.matches()) {
                    if (positiveInt(finish.group(1)) != requested.size() || seen.size() != requested.size())
                        throw new IllegalArgumentException();
                    done = true;
                } else if (error.matches()) {
                    long errno = Long.parseLong(error.group(2)), tid = Long.parseLong(error.group(3));
                    if (errno > Integer.MAX_VALUE || tid > Integer.MAX_VALUE ||
                            (tid != 0 && !requested.contains((int) tid)) || exit == 0) throw new IllegalArgumentException();
                    rejected = true; helperError = line;
                } else throw new IllegalArgumentException();
            }
            if (rejected) return result(State.REJECTED, exit, stdout, stderr, helperError);
            if (!done || exit != 0) throw new IllegalArgumentException();
            return result(clipped ? State.CLIPPED : State.APPLIED, exit, stdout, stderr,
                clipped ? "Kernel returned a different CPU mask; actual masks are in output" : "");
        } catch (IllegalArgumentException exception) {
            return result(State.INVALID_PROTOCOL, exit, stdout, stderr, "Invalid or incomplete affinity helper protocol");
        }
    }
    private static int positiveInt(String text) {
        int value = Integer.parseInt(text);
        if (value <= 0) throw new IllegalArgumentException();
        return value;
    }
    private static Result result(State state, Integer exit, String out, String err, String message) {
        return new Result(state, exit, out, err, message);
    }

    /** Field 22, after the final ')' that terminates the comm field (which may contain spaces/parentheses). */
    static long parseStartTicks(String stat) {
        int close = stat.lastIndexOf(')');
        if (close < 0 || close + 2 >= stat.length() || stat.charAt(close + 1) != ' ') return -1;
        String[] fields = stat.substring(close + 2).trim().split("\\s+");
        if (fields.length <= 19 || !fields[19].matches("[0-9]+")) return -1;
        try { long value = Long.parseLong(fields[19]); return value > 0 ? value : -1; }
        catch (NumberFormatException exception) { return -1; }
    }
    public static long readStartTicks(int pid) {
        return pid > 0 ? readStat(new File("/proc/" + pid + "/stat")) : -1;
    }
    public static long readThreadStartTicks(int pid, int tid) {
        return pid > 0 && tid > 0 ? readStat(new File("/proc/" + pid + "/task/" + tid + "/stat")) : -1;
    }
    private static long readStat(File file) {
        try { return parseStartTicks(new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8)); }
        catch (IOException exception) { return -1; }
    }
    private static long remaining(long deadline) { return Math.max(0, deadline - System.nanoTime()); }
    private static void close(java.io.Closeable stream) { try { stream.close(); } catch (IOException ignored) { } }
    private static final class Drain implements Runnable {
        final InputStream stream;
        final int limit;
        final ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        final CountDownLatch done = new CountDownLatch(1);
        volatile boolean overflow;
        volatile IOException failure;
        Drain(InputStream stream, int limit) { this.stream = stream; this.limit = limit; }
        void start(String name) { Thread t = new Thread(this, name); t.setDaemon(true); t.start(); }
        boolean await(long deadline) throws InterruptedException { return done.await(remaining(deadline), TimeUnit.NANOSECONDS); }
        synchronized String text() { return new String(bytes.toByteArray(), StandardCharsets.UTF_8); }
        public void run() {
            try {
                byte[] buffer = new byte[1024];
                int count;
                while ((count = stream.read(buffer)) != -1) {
                    synchronized (this) {
                        int keep = Math.min(count, limit - bytes.size());
                        bytes.write(buffer, 0, keep);
                        if (keep != count) overflow = true;
                    }
                }
            } catch (IOException exception) { failure = exception; }
            finally { done.countDown(); }
        }
    }
}
