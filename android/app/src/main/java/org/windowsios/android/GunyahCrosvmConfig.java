package org.windowsios.android;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;

/**
 * Pure Java 8 launch plan for the DroidVM crosvm Gunyah backend; never starts a process.
 * Argument syntax was checked against Droid-VM/DroidVM crosvm source at
 * af002f57b08b7d993c32cf4d5157111341e8d7b5 (September 12). Runtime package layout
 * below is an inferred packaging contract, not evidence that a prebuilt matches it.
 * Stock-device, Windows/firmware compatibility and absence of module dependencies
 * still require device validation; checking artifacts is not such a capability probe.
 *
 * The caller creates a private (0700) run directory and its disk.qcow2 overlay backed
 * by the separate raw windows-gunyah.img. It also owns port allocation, supervision,
 * root policy, cleanup and VNC authentication. No ISO, modules, shell or extra args.
 */
final class GunyahCrosvmConfig {
    static final String BASE_DISK_NAME = "windows-gunyah.img";
    static final String BINARY = "usr/bin/crosvm";
    static final String FIRMWARE = "usr/share/droidvm/edk2-gunyah.fd";
    static final int MIN_MEMORY_MIB = 512, MAX_MEMORY_MIB = 4096;
    static final int MAX_CORES = 4;
    static final int MAX_SOCKET_UTF8_BYTES = 100;

    private GunyahCrosvmConfig() { }

    /** Plans an existing per-run overlay; does not create or inspect that overlay. */
    static List<String> build(File runtime, File runDisk, File runDirectory,
                              int memoryMiB, int cores, int vncPort, String password) {
        environment(runtime);
        path(runDirectory, "Private run directory");
        path(runDisk, "Run overlay");
        if (!"disk.qcow2".equals(runDisk.getName())
                || !runDirectory.equals(runDisk.getParentFile()))
            throw new IllegalArgumentException("Run overlay must be disk.qcow2 directly in run directory");
        if (memoryMiB < MIN_MEMORY_MIB || memoryMiB > MAX_MEMORY_MIB)
            throw new IllegalArgumentException("Gunyah memory must be 512..4096 MiB");
        if (cores < 1 || cores > MAX_CORES)
            throw new IllegalArgumentException("Gunyah cores must be 1..4");
        if (vncPort < 1024 || vncPort > 65535)
            throw new IllegalArgumentException("VNC port must be 1024..65535");
        if (password == null || !password.matches("[A-Za-z0-9_-]{8}"))
            throw new IllegalArgumentException("VNC password must be exactly eight safe ASCII characters");
        String control = path(new File(runDirectory, "control.sock"), "Control socket");
        if (control.getBytes(StandardCharsets.UTF_8).length > MAX_SOCKET_UTF8_BYTES)
            throw new IllegalArgumentException("Unix socket path exceeds 100 UTF-8 bytes");
        List<String> argv = new ArrayList<String>();
        argv.add(path(new File(runtime, BINARY), "crosvm executable"));
        argv.add("run");
        pair(argv, "--hypervisor", "gunyah");
        Collections.addAll(argv, "--protected-vm-without-firmware", "--disable-sandbox",
                "--no-balloon", "--no-pmu", "--no-rng", "--no-smt", "--no-usb");
        pair(argv, "--mem", Integer.toString(memoryMiB));
        pair(argv, "--cpus", Integer.toString(cores));
        pair(argv, "--swiotlb", "64");
        pair(argv, "--socket", control);
        // crosvm uses serde_keyvalue, not QEMU's comma doubling convention.
        pair(argv, "--block", "path=" + path(runDisk, "Run overlay"));
        pair(argv, "--simplefb", "width=1280,height=720,poll-hz=30");
        pair(argv, "--vnc-server", "host=127.0.0.1,port=" + vncPort + ",password=" + password + ",view-only=false,screen=simplefb");
        pair(argv, "--serial", "type=file,path="
                + path(new File(runDirectory, "serial.log"), "Serial log") + ",console,earlycon");
        argv.add(path(new File(runtime, FIRMWARE), "Gunyah firmware"));
        return Collections.unmodifiableList(argv);
    }

    /** Loader state only. No unverified GUNYAH_LOWMEM_FENCE or module settings. */
    static Map<String, String> environment(File runtime) {
        String root = path(runtime, "Runtime root");
        int driveEnd = File.separatorChar == '\\' && root.length() > 2 && root.charAt(1) == ':' ? 2 : 0;
        if (root.indexOf(':', driveEnd) >= 0)
            throw new IllegalArgumentException("Runtime root contains loader separator");
        return Collections.singletonMap("LD_LIBRARY_PATH", path(new File(runtime, "usr/lib"), "Runtime libraries"));
    }

    /** Requires a raw base image; the caller creates the qcow2 run overlay separately. */
    static void validateArtifacts(File runtime, File baseDisk) throws IOException {
        environment(runtime);
        path(baseDisk, "Separate raw Gunyah disk");
        if (!BASE_DISK_NAME.equals(baseDisk.getName()))
            throw new IllegalArgumentException("Use the separate windows-gunyah.img base disk");
        File executable = new File(runtime, BINARY);
        regular(executable, "crosvm executable");
        if (!executable.canExecute()) throw new IOException("crosvm executable lacks execute permission");
        if (!new File(runtime, "usr/lib").isDirectory())
            throw new IOException("Missing runtime library directory");
        regular(new File(runtime, FIRMWARE), "Gunyah firmware");
        regular(baseDisk, "Separate raw Gunyah disk");
        if (!BASE_DISK_NAME.equals(baseDisk.getCanonicalFile().getName()))
            throw new IOException("Gunyah base disk resolves to another backend image name");
        try (FileInputStream input = new FileInputStream(baseDisk)) {
            if (input.read() == 'Q' && input.read() == 'F' && input.read() == 'I' && input.read() == 0xfb)
                throw new IOException("Base disk is qcow, expected a raw image");
        }
    }

    private static String path(File file, String label) {
        if (file == null || !file.isAbsolute())
            throw new IllegalArgumentException(label + " must be absolute");
        String value = file.getPath();
        if (!file.toPath().normalize().equals(file.toPath()))
            throw new IllegalArgumentException(label + " must have no dot segments");
        // Windows host-only tests use native File objects; emit forward slashes there.
        // On Android/Linux a literal backslash is rejected like other keyvalue syntax.
        if (File.separatorChar == '\\') value = value.replace('\\', '/');
        for (int i = 0; i < value.length(); i++) {
            char c = value.charAt(i);
            if (Character.isISOControl(c) || ",=\"'[]\\".indexOf(c) >= 0)
                throw new IllegalArgumentException(label + " contains keyvalue syntax or control characters");
            if (Character.isHighSurrogate(c)) {
                if (i + 1 >= value.length() || !Character.isLowSurrogate(value.charAt(i + 1)))
                    throw new IllegalArgumentException(label + " contains invalid Unicode");
                i++;
            } else if (Character.isLowSurrogate(c)) {
                throw new IllegalArgumentException(label + " contains invalid Unicode");
            }
        }
        return value;
    }

    private static void regular(File file, String label) throws IOException {
        if (!file.isFile() || !file.canRead() || file.length() == 0)
            throw new IOException(label + " is missing, unreadable or empty: " + file.getPath());
    }

    private static void pair(List<String> argv, String option, String value) {
        argv.add(option);
        argv.add(value);
    }
}
