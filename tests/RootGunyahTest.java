package org.windowsios.android;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.concurrent.atomic.AtomicReference;

/** Host-only shell fixtures; never invokes su or a Gunyah device. Pass a POSIX sh path. */
public final class RootGunyahTest {
    private static String shell;
    private static Path temporary;
    private static int fixtures;

    private static RootGunyah.Result run(String script, long timeout) throws Exception {
        Path fixture = temporary.resolve("helper ' quoted " + (++fixtures) + ".sh");
        Files.write(fixture, script.getBytes(StandardCharsets.UTF_8));
        RootGunyah.Launcher launcher = command -> {
            assert command.length == 3 && command[0].equals("su") && command[1].equals("-c");
            assert command[2].startsWith("exec '") && command[2].endsWith(" --probe");
            // Git's Windows sh emulates exec with a child: use direct launch for
            // timeout/cancel fixtures so Process.destroy owns the looping process.
            if (script.equals("while :; do :; done\n"))
                return new ProcessBuilder(shell, fixture.toString(), "--probe").start();
            // Execute the very same shell-quoted path via sh, without requiring executable bits.
            String invocation = command[2].substring("exec ".length());
            return new ProcessBuilder(shell, "-c", "exec " + RootGunyah.shellQuote(shell) + " " + invocation).start();
        };
        return RootGunyah.probe(fixture.toFile(), timeout, launcher);
    }

    private static String output(String line, int exit) {
        return "[ \"$1\" = --probe ] || exit 98\n"
            + "lease=$(dd bs=1 count=1 2>/dev/null)\n[ \"$lease\" = G ] || exit 97\n"
            + "printf '%s\\n' '" + line + "'\nexit " + exit + "\n";
    }

    private static void lifecycle(String mode) throws Exception {
        long start = System.nanoTime();
        if (mode.equals("cancel")) {
            AtomicReference<Throwable> cancellation = new AtomicReference<>();
            Thread caller = new Thread(() -> {
                try { run("while :; do :; done\n", 30000); }
                catch (Throwable exception) { cancellation.set(exception); }
            });
            caller.start();
            Thread.sleep(200);
            RootGunyah.Result busy = RootGunyah.probe(temporary.resolve("unused").toFile(), 1000,
                command -> { throw new AssertionError("Concurrent probe launched"); });
            assert busy.state == RootGunyah.State.BUSY;
            caller.interrupt();
            caller.join(3000);
            assert !caller.isAlive() && cancellation.get() instanceof InterruptedException;
        } else {
            String fixture = mode.equals("descendant") ?
                "sleep 2 &\nprintf 'WIGUNYAH 1 OK uid=0 create=1\\n'\nexit 0\n" :
                "while :; do :; done\n";
            RootGunyah.Result result = run(fixture, 200);
            assert result.state == RootGunyah.State.TIMEOUT && result.rootGranted == null;
            assert (System.nanoTime() - start) / 1_000_000 < 1500;
        }
        RootGunyah.Result cooling = RootGunyah.probe(temporary.resolve("unused").toFile(), 1000,
            command -> { throw new AssertionError("Probe launched during cooldown"); });
        assert RootGunyah.COOLDOWN_MILLIS >= 20000 && cooling.state == RootGunyah.State.BUSY;
    }

    public static void main(String[] arguments) throws Exception {
        if (arguments.length < 1 || arguments.length > 2)
            throw new IllegalArgumentException("Pass a host POSIX sh executable and optional lifecycle case");
        shell = new File(arguments[0]).getAbsolutePath();
        temporary = Files.createTempDirectory("root-gunyah-tests-");
        try {
            if (arguments.length == 2) { lifecycle(arguments[1]); return; }
            RootGunyah.Result result = run(output("WIGUNYAH 1 OK uid=0 create=1", 0), 5000);
            assert result.available() && Boolean.TRUE.equals(result.rootGranted) && result.exitCode == 0;
            result = run(output("WIGUNYAH 1 ERROR uid=2000 stage=root errno=1", 1), 5000);
            assert result.state == RootGunyah.State.REJECTED && Boolean.FALSE.equals(result.rootGranted);
            result = run("printf '%s\\n' 'device denied' >&2\n" +
                output("WIGUNYAH 1 ERROR uid=0 stage=open errno=13", 1), 5000);
            assert result.state == RootGunyah.State.REJECTED && Boolean.TRUE.equals(result.rootGranted);
            assert result.stderr.equals("device denied\n");
            for (String line : new String[]{"", "WIGUNYAH 2 OK uid=0 create=1", "banner",
                    "WIGUNYAH 1 OK uid=0 create=0", "WIGUNYAH 1 OK uid=1000 create=1",
                    "WIGUNYAH 1 ERROR uid=0 stage=unknown errno=1",
                    "WIGUNYAH 1 ERROR uid=4294967296 stage=root errno=1",
                    "WIGUNYAH 1 ERROR uid=0 stage=root errno=1",
                    "WIGUNYAH 1 ERROR uid=2000 stage=create errno=1"}) {
                result = run(output(line, 1), 5000);
                assert result.state == RootGunyah.State.INVALID_PROTOCOL : line;
                assert result.rootGranted == null;
            }
            result = run(output("WIGUNYAH 1 OK uid=0 create=1", 1), 5000);
            assert !result.available() && result.rootGranted == null;
            result = run(output("WIGUNYAH 1 ERROR uid=0 stage=create errno=13", 0), 5000);
            assert result.state == RootGunyah.State.INVALID_PROTOCOL;
            result = run("printf 'WIGUNYAH 1 OK uid=0 create=1\\nbanner\\n'\n", 5000);
            assert result.state == RootGunyah.State.INVALID_PROTOCOL;
            // Both pipes exceed typical pipe capacity: sequential collection would deadlock.
            result = run("i=0\nwhile [ $i -lt 3000 ]; do\n"
                + "printf 'abcdefghijklmnopqrstuvwxyz0123456789\\n'\n"
                + "printf 'abcdefghijklmnopqrstuvwxyz0123456789\\n' >&2\ni=$((i+1))\ndone\n", 10000);
            assert result.state == RootGunyah.State.OUTPUT_LIMIT;
            assert result.stdout.getBytes(StandardCharsets.UTF_8).length <= RootGunyah.OUTPUT_LIMIT;
            assert result.stderr.getBytes(StandardCharsets.UTF_8).length <= RootGunyah.OUTPUT_LIMIT;
            // Isolate each lifecycle case so production's 20-second cooldown stays real.
            String javaCommand = new File(System.getProperty("java.home"), "bin/java" +
                (System.getProperty("os.name").startsWith("Windows") ? ".exe" : "")).getPath();
            for (String mode : new String[]{"timeout", "descendant", "cancel"}) {
                Process child = new ProcessBuilder(javaCommand, "-ea", "-cp", System.getProperty("java.class.path"),
                    RootGunyahTest.class.getName(), shell, mode).inheritIO().start();
                if (!child.waitFor(8, java.util.concurrent.TimeUnit.SECONDS)) {
                    child.destroyForcibly(); throw new AssertionError("Lifecycle case hung: " + mode);
                }
                assert child.exitValue() == 0 : mode;
            }
            boolean launchFailed = false;
            try {
                RootGunyah.probe(temporary.resolve("missing").toFile(), 1000,
                    command -> { throw new IOException("fixture: su missing"); });
            } catch (IOException expected) { launchFailed = true; }
            assert launchFailed;
            for (String bad : new String[]{"abc\0def", "abc\ndef", "abc\rdef"}) {
                boolean rejected = false;
                try { RootGunyah.shellQuote(bad); } catch (IllegalArgumentException expected) { rejected = true; }
                assert rejected;
            }
            System.out.println("PASS: explicit root probe, quoted paths, strict protocol, concurrent bounded output, timeout and cancellation");
        } finally {
            try (java.util.stream.Stream<Path> files = Files.list(temporary)) {
                for (Path file : (Iterable<Path>)files::iterator) Files.deleteIfExists(file);
            }
            Files.deleteIfExists(temporary);
        }
    }
}
