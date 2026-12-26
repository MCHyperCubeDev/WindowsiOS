package org.windowsios.android;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Map;

public final class GunyahCrosvmConfigTest {
    private static int checks;
    private static void check(boolean value, String message) {
        checks++;
        if (!value) throw new AssertionError(message);
    }
    private static void reject(Runnable operation) {
        checks++;
        try { operation.run(); throw new AssertionError("Accepted invalid configuration"); }
        catch (IllegalArgumentException expected) { }
    }
    private static void missing(File runtime, File disk) throws IOException {
        checks++;
        try {
            GunyahCrosvmConfig.validateArtifacts(runtime, disk);
            throw new AssertionError("Accepted invalid artifacts");
        } catch (IOException expected) { }
    }
    private static String p(File file) { return file.getPath().replace(File.separatorChar, '/'); }
    private static String after(List<String> argv, String flag) { return argv.get(argv.indexOf(flag) + 1); }
    private static void put(File file) throws IOException {
        Files.createDirectories(file.getParentFile().toPath());
        Files.write(file.toPath(), new byte[]{1});
    }
    private static List<String> build(File runtime, File run) {
        return GunyahCrosvmConfig.build(runtime, new File(run, "disk.qcow2"), run, 1024, 1, 5901, "Abc_12-3");
    }
    public static void main(String[] args) throws Exception {
        Path temporary = Files.createTempDirectory("gc-");
        try {
            File runtime = temporary.resolve("runtime space").toFile();
            File run = temporary.resolve("run").toFile();
            File disk = new File(run, "disk.qcow2");
            File base = temporary.resolve("windows-gunyah.img").toFile();
            List<String> plan = build(runtime, run);
            List<String> expected = Arrays.asList(
                p(new File(runtime, "usr/bin/crosvm")), "run", "--hypervisor", "gunyah",
                "--protected-vm-without-firmware", "--disable-sandbox", "--no-balloon", "--no-pmu",
                "--no-rng", "--no-smt", "--no-usb", "--mem", "1024", "--cpus", "1", "--swiotlb", "64",
                "--socket", p(new File(run, "control.sock")), "--block", "path=" + p(disk),
                "--simplefb", "width=1280,height=720,poll-hz=30", "--vnc-server",
                "host=127.0.0.1,port=5901,password=Abc_12-3,view-only=false,screen=simplefb", "--serial",
                "type=file,path=" + p(new File(run, "serial.log")) + ",console,earlycon",
                p(new File(runtime, "usr/share/droidvm/edk2-gunyah.fd")));
            check(plan.equals(expected), "Unexpected fixed argv: " + plan);
            check(!runtime.exists() && !run.exists(), "Planning modified filesystem");
            HashSet<String> flags = new HashSet<String>();
            for (String arg : plan) if (arg.startsWith("--")) check(flags.add(arg), "Duplicate flag " + arg);
            check(!plan.toString().contains("qemu") && !plan.toString().contains("qmp"), "Old backend arguments");
            String safePassword = new String(new char[]{'1', '2', '3', '4', '5', '6', '7', '8'});
            for (int mem : new int[]{512, 513, 1024, 4096}) for (int cores = 1; cores <= 4; cores++) {
                List<String> varied = GunyahCrosvmConfig.build(runtime, disk, run, mem, cores, 65535, safePassword);
                check(after(varied, "--mem").equals(Integer.toString(mem)), "Memory clamped");
                check(after(varied, "--cpus").equals(Integer.toString(cores)), "CPU count clamped");
                check(after(varied, "--vnc-server").equals("host=127.0.0.1,port=65535,password=" + safePassword + ",view-only=false,screen=simplefb"), "VNC exposure/auth");
            }
            check(after(GunyahCrosvmConfig.build(runtime, disk, run, 512, 1, 1024, "_-abCD09"), "--vnc-server")
                    .equals("host=127.0.0.1,port=1024,password=_-abCD09,view-only=false,screen=simplefb"), "Lower port boundary");
            for (int mem : new int[]{Integer.MIN_VALUE, -1, 0, 511, 4097, Integer.MAX_VALUE})
                reject(() -> GunyahCrosvmConfig.build(runtime, disk, run, mem, 1, 5901, "12345678"));
            for (int cores : new int[]{Integer.MIN_VALUE, 0, 5, Integer.MAX_VALUE})
                reject(() -> GunyahCrosvmConfig.build(runtime, disk, run, 1024, cores, 5901, "12345678"));
            for (int port : new int[]{Integer.MIN_VALUE, 0, 1023, 65536, Integer.MAX_VALUE})
                reject(() -> GunyahCrosvmConfig.build(runtime, disk, run, 1024, 1, port, "12345678"));
            for (String password : new String[]{null, "", "1234567", "123456789", "1234567,", "1234567=", "1234567\n", "1234567é", "１２３４５６７８"})
                reject(() -> GunyahCrosvmConfig.build(runtime, disk, run, 1024, 1, 5901, password));
            reject(() -> build(null, run));
            reject(() -> build(runtime, null));
            reject(() -> build(new File("relative"), run));
            reject(() -> build(runtime, new File("relative")));
            reject(() -> GunyahCrosvmConfig.build(runtime, null, run, 1024, 1, 5901, "12345678"));
            reject(() -> GunyahCrosvmConfig.build(runtime, base, run, 1024, 1, 5901, "12345678"));
            reject(() -> GunyahCrosvmConfig.build(runtime, new File(temporary.toFile(), "disk.qcow2"), run, 1024, 1, 5901, "12345678"));
            reject(() -> build(new File(runtime, "../other"), run));
            for (char bad : new char[]{',', '=', '\'', '"', '[', ']', 0, 1, '\t', '\n', '\r', 31, 127, 159, '\ud800', '\udc00'}) {
                File invalid = new File(temporary.toFile(), "bad" + bad);
                reject(() -> build(invalid, run));
                reject(() -> build(runtime, invalid));
            }
            if (File.separatorChar != '\\') reject(() -> build(new File(temporary.toFile(), "bad\\name"), run));
            reject(() -> GunyahCrosvmConfig.environment(new File(temporary.toFile(), "bad:loader")));
            int padding = 100 - p(new File(run, "control.sock")).getBytes(StandardCharsets.UTF_8).length - 1;
            check(padding > 0, "Temporary path too long for socket boundary test");
            File boundary = new File(run, String.join("", Collections.nCopies(padding, "a")));
            check(after(build(runtime, boundary), "--socket").getBytes(StandardCharsets.UTF_8).length == 100, "Socket boundary");
            reject(() -> build(runtime, new File(boundary.getPath() + "a")));
            reject(() -> build(runtime, new File(run, String.join("", Collections.nCopies(40, "界")))));
            Map<String, String> env = GunyahCrosvmConfig.environment(runtime);
            check(env.size() == 1 && p(new File(runtime, "usr/lib")).equals(env.get("LD_LIBRARY_PATH")), "Loader environment");
            checks++;
            try { plan.add("--hugepages"); throw new AssertionError("Mutable argv"); }
            catch (UnsupportedOperationException expectedFailure) { }
            checks++;
            try { env.put("GUNYAH_LOWMEM_FENCE", "0"); throw new AssertionError("Mutable environment"); }
            catch (UnsupportedOperationException expectedFailure) { }
            missing(runtime, base);
            File binary = new File(runtime, GunyahCrosvmConfig.BINARY);
            put(binary);
            check(binary.setExecutable(true, true) && binary.canExecute(), "Executable fixture permission");
            missing(runtime, base);
            Files.createDirectories(new File(runtime, "usr/lib").toPath());
            File firmware = new File(runtime, GunyahCrosvmConfig.FIRMWARE);
            missing(runtime, base);
            put(firmware);
            missing(runtime, base);
            put(base);
            GunyahCrosvmConfig.validateArtifacts(runtime, base);
            check(true, "Raw artifact fixture accepted");
            for (byte[] magic : new byte[][]{{'Q', 'F', 'I', (byte)0xfb}, {'Q', 'F', 'I', (byte)0xfb, 0, 0, 0, 3}}) {
                Files.write(base.toPath(), magic);
                missing(runtime, base);
            }
            Files.write(base.toPath(), new byte[]{'Q', 'F', 'I', 0});
            GunyahCrosvmConfig.validateArtifacts(runtime, base);
            check(true, "Raw bytes resembling partial QCOW magic accepted");
            Files.write(base.toPath(), new byte[0]);
            missing(runtime, base);
            put(base);
            Files.write(firmware.toPath(), new byte[0]);
            missing(runtime, base);
            put(firmware);
            Files.write(binary.toPath(), new byte[0]);
            missing(runtime, base);
            reject(() -> {
                try { GunyahCrosvmConfig.validateArtifacts(runtime, new File(temporary.toFile(), "windows.img")); }
                catch (IOException unexpected) { throw new AssertionError(unexpected); }
            });
        } finally {
            try (java.util.stream.Stream<Path> entries = Files.walk(temporary)) {
                for (Path entry : entries.sorted(java.util.Comparator.reverseOrder()).toArray(Path[]::new)) Files.delete(entry);
            }
        }
        System.out.println("PASS: crosvm typed argv, loopback authentication, raw base and artifact validation (" + checks + " checks)");
    }
}
