package org.windowsios.android;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.concurrent.atomic.AtomicReference;

/** Real host sh fixtures: no su or affinity system call is executed. */
public final class RootCpuAffinityTest {
    private static String shell;
    private static Path temporary;
    private static int fixtures;
    private static RootCpuAffinity.Result run(String script, long timeout) throws Exception {
        Path fixture = temporary.resolve("helper ' quoted " + (++fixtures) + ".sh");
        Files.write(fixture, script.getBytes(StandardCharsets.UTF_8));
        return RootCpuAffinity.apply(fixture.toFile(), 123, 10001, 456,
            new int[]{321,322}, new long[]{654,655}, "2,0", timeout, command -> {
                assert command.length == 3 && command[0].equals("su") && command[1].equals("-c");
                assert command[2].endsWith(" --pid 123 --uid 10001 --start 456 --cpus '0,2' --thread 321:654 --thread 322:655");
                if (script.equals("while :; do :; done\n"))
                    return new ProcessBuilder(shell, fixture.toString()).start();
                return new ProcessBuilder(shell, "-c", "exec " + RootGunyah.shellQuote(shell) + " " + command[2].substring(5)).start();
            });
    }
    private static String output(String lines, int exit) {
        return "[ \"$1\" = --pid ] && [ \"$2\" = 123 ] || exit 98\n"
            + "lease=$(dd bs=1 count=1 2>/dev/null)\n[ \"$lease\" = G ] || exit 97\n"
            + "printf '%s\\n' '" + lines + "'\nexit " + exit + "\n";
    }
    private static final String GOOD = "WIAFFINITY 1 THREAD tid=321 cpus=0,2 exact=1\n"
        + "WIAFFINITY 1 THREAD tid=322 cpus=0,2 exact=1\nWIAFFINITY 1 DONE count=2";
    private static void lifecycle(String mode) throws Exception {
        if (mode.equals("cancel")) {
            AtomicReference<Throwable> failure = new AtomicReference<>();
            Thread worker = new Thread(() -> {
                try { run("while :; do :; done\n", 30000); }
                catch (Throwable exception) { failure.set(exception); }
            });
            worker.start(); Thread.sleep(200);
            RootCpuAffinity.Result busy = run(output(GOOD, 0), 1000);
            assert busy.state == RootCpuAffinity.State.BUSY;
            worker.interrupt(); worker.join(3000);
            assert !worker.isAlive() && failure.get() instanceof InterruptedException;
        } else {
            long start = System.nanoTime();
            String fixture = mode.equals("descendant") ? "sleep 2 &\nprintf '%s\\n' '" + GOOD + "'\n" : "while :; do :; done\n";
            assert run(fixture, 200).state == RootCpuAffinity.State.TIMEOUT;
            assert (System.nanoTime() - start) / 1000000 < 1500;
        }
        assert RootCpuAffinity.COOLDOWN_MILLIS >= 20000;
        assert run(output(GOOD, 0), 1000).state == RootCpuAffinity.State.BUSY;
    }
    public static void main(String[] arguments) throws Exception {
        shell = new File(arguments[0]).getAbsolutePath();
        temporary = Files.createTempDirectory("root-affinity-tests-");
        try {
            if (arguments.length == 2) { lifecycle(arguments[1]); return; }
            assert run(output(GOOD, 0), 5000).success;
            // Public helper bounds allow 64 threads each returning the complete 1024-CPU mask.
            int[] broadTids = new int[64]; long[] broadStarts = new long[64];
            String broadMask = CpuAffinity.normalized("0-1023");
            StringBuilder broadProtocol = new StringBuilder();
            for (int i = 0; i < 64; i++) {
                broadTids[i] = 1000 + i; broadStarts[i] = 2000 + i;
                broadProtocol.append("WIAFFINITY 1 THREAD tid=").append(broadTids[i])
                    .append(" cpus=").append(broadMask).append(" exact=1\n");
            }
            broadProtocol.append("WIAFFINITY 1 DONE count=64");
            Path broadFixture = temporary.resolve("broad.sh");
            Files.write(broadFixture, output(broadProtocol.toString(), 0).getBytes(StandardCharsets.UTF_8));
            assert RootCpuAffinity.apply(broadFixture.toFile(), 123, 10001, 456,
                broadTids, broadStarts, broadMask, 10000, command ->
                    new ProcessBuilder(shell, "-c", "exec " + RootGunyah.shellQuote(shell) + " " + command[2].substring(5)).start()).success;
            RootCpuAffinity.Result clipped = run(output(GOOD.replace("tid=321 cpus=0,2 exact=1", "tid=321 cpus=0 exact=0"), 0), 5000);
            assert clipped.state == RootCpuAffinity.State.CLIPPED && !clipped.success && clipped.output.contains("cpus=0 exact=0");
            assert run(output("WIAFFINITY 1 ERROR stage=identity errno=3 tid=321", 1), 5000).state == RootCpuAffinity.State.REJECTED;
            for (String bad : new String[]{"", "banner\n" + GOOD,
                    GOOD.replace("tid=322", "tid=321"), GOOD.replace("tid=322", "tid=323"),
                    GOOD.replace("count=2", "count=1"), GOOD.replace("cpus=0,2", "cpus=2,0"),
                    GOOD.replace("cpus=0,2", "cpus=0,1024"), GOOD.replace("exact=1", "exact=0"),
                    GOOD.replace("cpus=0,2", "cpus=0-2"), GOOD + "\nextra",
                    "WIAFFINITY 1 THREAD tid=321 cpus=0,2 exact=1", "WIAFFINITY 1 DONE count=2",
                    "WIAFFINITY 1 ERROR stage=identity errno=3 tid=999"}) {
                assert run(output(bad, 0), 5000).state == RootCpuAffinity.State.INVALID_PROTOCOL : bad;
            }
            assert run(output(GOOD, 1), 5000).state == RootCpuAffinity.State.INVALID_PROTOCOL;
            int floodLines = RootCpuAffinity.STDOUT_LIMIT / 36 + 1024;
            RootCpuAffinity.Result limit = run("i=0\nwhile [ $i -lt " + floodLines + " ]; do\nprintf 'abcdefghijklmnopqrstuvwxyz0123456789\\n'\nprintf 'abcdefghijklmnopqrstuvwxyz0123456789\\n' >&2\ni=$((i+1))\ndone\n", 15000);
            assert limit.state == RootCpuAffinity.State.OUTPUT_LIMIT;
            assert limit.stdout.length() <= RootCpuAffinity.STDOUT_LIMIT && limit.stderr.length() <= RootCpuAffinity.STDERR_LIMIT;
            for (String badCpus : new String[]{"", "auto", "-1", "0;id", "1024"}) {
                boolean rejected = false;
                try {
                    RootCpuAffinity.apply(temporary.resolve("unused").toFile(), 1, 1, 1,
                        new int[]{2}, new long[]{2}, badCpus, 1000,
                        command -> { throw new AssertionError("Invalid CPU list launched helper"); });
                } catch (IllegalArgumentException expected) { rejected = true; }
                assert rejected : badCpus;
            }
            boolean duplicatesRejected = false;
            try {
                RootCpuAffinity.apply(temporary.resolve("unused").toFile(), 1, 1, 1,
                    new int[]{2,2}, new long[]{2,2}, "0", 1000,
                    command -> { throw new AssertionError("Duplicate TID launched helper"); });
            } catch (IllegalArgumentException expected) { duplicatesRejected = true; }
            assert duplicatesRejected;
            boolean failed = false;
            try {
                RootCpuAffinity.apply(temporary.resolve("missing").toFile(), 1, 1, 1,
                    new int[]{2}, new long[]{2}, "0", 1000, command -> { throw new IOException("missing su"); });
            } catch (IOException expected) { failed = true; }
            assert failed;
            // Launch failure also revokes the lease and cools down: lifecycle tests use fresh JVMs.
            String javaCommand = new File(System.getProperty("java.home"), "bin/java" +
                (System.getProperty("os.name").startsWith("Windows") ? ".exe" : "")).getPath();
            for (String mode : new String[]{"timeout", "descendant", "cancel"}) {
                Process child = new ProcessBuilder(javaCommand, "-ea", "-cp", System.getProperty("java.class.path"),
                    RootCpuAffinityTest.class.getName(), shell, mode).inheritIO().start();
                if (!child.waitFor(8, java.util.concurrent.TimeUnit.SECONDS)) {
                    child.destroyForcibly(); throw new AssertionError("Lifecycle hung: " + mode);
                }
                assert child.exitValue() == 0 : mode;
            }
            System.out.println("PASS: root affinity quoted argv, lease, strict protocol, actual clipped masks, bounded drains, timeout/cancel/cooldown");
        } finally {
            try (java.util.stream.Stream<Path> files = Files.list(temporary)) {
                for (Path file : (Iterable<Path>)files::iterator) Files.deleteIfExists(file);
            }
            Files.deleteIfExists(temporary);
        }
    }
}
