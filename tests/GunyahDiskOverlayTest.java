package org.windowsios.android;

import java.io.File;
import java.io.IOException;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.Comparator;
import java.util.concurrent.TimeUnit;

/** Standalone Java 8 test; --require-qemu makes missing QEMU tools a failure.
 * Uses native sh on Unix or WSL on Windows. No Android or guest-I/O implementation.
 */
public final class GunyahDiskOverlayTest {
    private static int checks;
    private interface Operation { void run() throws Exception; }
    private static void check(boolean result, String message) {
        checks++;
        if (!result) throw new AssertionError(message);
    }
    private static void reject(Operation operation) throws Exception {
        checks++;
        try { operation.run(); } catch (IOException expected) { return; }
        throw new AssertionError("Accepted invalid file or path");
    }
    private static File raw(Path directory, String name, long size) throws Exception {
        File file = directory.resolve(name).toFile().getCanonicalFile();
        try (RandomAccessFile output = new RandomAccessFile(file, "rw")) {
            output.setLength(size);
            if (size >= 512) {
                byte[] sector = new byte[512];
                Arrays.fill(sector, (byte) 0x5a);
                output.write(sector);
                if (size >= 1024) {
                    output.seek(size - 512);
                    Arrays.fill(sector, (byte) 0x3c);
                    output.write(sector);
                }
            }
        }
        return file;
    }
    private static void parse(File base, File overlay) throws Exception {
        byte[] bytes = Files.readAllBytes(overlay.toPath());
        check(bytes.length == 262144, "Physical allocation length");
        ByteBuffer b = ByteBuffer.wrap(bytes).order(ByteOrder.BIG_ENDIAN);
        check(b.getInt(0) == 0x514649fb && b.getInt(4) == 3, "QCOW2 v3 magic");
        check(b.getLong(8) == 128, "Backing filename offset");
        byte[] name = base.getCanonicalPath().getBytes(StandardCharsets.UTF_8);
        check(b.getInt(16) == name.length, "Backing filename UTF-8 byte count");
        check(Arrays.equals(name, Arrays.copyOfRange(bytes, 128, 128 + name.length)), "Backing name");
        check(b.getInt(20) == 16 && b.getLong(24) == base.length(), "Cluster and virtual size");
        check(b.getInt(32) == 0, "No encryption");
        long coverage = (65536L / 8) * 65536;
        check(b.getInt(36) == (base.length() + coverage - 1) / coverage, "L1 entry count");
        check(b.getLong(40) == 3 * 65536L, "L1 offset");
        check(b.getLong(48) == 65536 && b.getInt(56) == 1, "Refcount table layout");
        check(b.getInt(60) == 0 && b.getLong(64) == 0, "No snapshots");
        check(b.getLong(72) == 0 && b.getLong(80) == 0 && b.getLong(88) == 0, "No feature flags");
        check(b.getInt(96) == 4 && b.getInt(100) == 104, "16-bit refcounts and v3 header length");
        check(b.getInt(104) == 0xe2792aca && b.getInt(108) == 3, "Backing format extension");
        check(bytes[112] == 'r' && bytes[113] == 'a' && bytes[114] == 'w', "Explicit raw format");
        for (int i = 115; i < 128; i++) check(bytes[i] == 0, "Extension padding/terminator at " + i);
        check(b.getLong(65536) == 2 * 65536L, "Refcount table entry zero points to block");
        for (int i = 65544; i < 131072; i++) check(bytes[i] == 0, "Unused refcount table bytes");
        for (int i = 0; i < 4; i++) check(b.getShort(131072 + i * 2) == 1, "Allocated metadata refcount");
        for (int i = 131080; i < bytes.length; i++) check(bytes[i] == 0, "Unused refcounts/empty L1");
    }
    private static String unixPath(File file) {
        String path = file.getAbsolutePath().replace('\\', '/');
        if (File.separatorChar == '\\') return "/mnt/" + Character.toLowerCase(path.charAt(0)) + path.substring(2);
        return path;
    }
    private static void qemu(File base, File overlay, boolean required) throws Exception {
        // Override the backing path while opening: a Windows-created header contains a
        // Windows absolute path, whereas WSL QEMU uses Linux names. Metadata is unchanged.
        String script = "set -eu\n"
                + "if [ -n \"$3\" ]; then PATH=\"$3:$PATH\"; export PATH; fi\n"
                + "command -v qemu-img >/dev/null 2>&1 && command -v qemu-io >/dev/null 2>&1 || exit 77\n"
                + "work=$(mktemp -d)\ntrap 'rm -rf \"$work\"' EXIT\n"
                + "cp -- \"$1\" \"$work/base.raw\"\ncp -- \"$2\" \"$work/disk.qcow2\"\n"
                + "cd \"$work\"\nsha256sum base.raw > before.sha256\n"
                + "qemu-img info --output=json -f qcow2 disk.qcow2\n"
                + "opts=driver=qcow2,file.filename=$work/disk.qcow2,backing.driver=raw,backing.file.filename=$work/base.raw\n"
                + "qemu-img check --image-opts \"$opts\"\n"
                + "qemu-io --image-opts -c 'read -P 0x5a 0 512' -c 'read -P 0 65536 512' -c 'read -P 0x3c 1048064 512' \"$opts\"\n"
                + "qemu-io --image-opts -c 'write -P 0xa5 0 512' -c 'write -P 0x7e 65536 512' -c flush \"$opts\"\n"
                + "qemu-io --image-opts -c 'read -P 0xa5 0 512' -c 'read -P 0x7e 65536 512' -c 'read -P 0x3c 1048064 512' \"$opts\"\n"
                + "qemu-img check --image-opts \"$opts\"\nsha256sum -c before.sha256\n"
                + "echo 'PASS: QEMU backing reads, overlay write/reopen, refcounts, unchanged base SHA-256'\n";
        ProcessBuilder builder = File.separatorChar == '\\'
                ? new ProcessBuilder("wsl", "--exec", "sh", "-s", "--", unixPath(base), unixPath(overlay),
                        System.getProperty("gunyah.qemuBin", ""))
                : new ProcessBuilder("sh", "-s", "--", unixPath(base), unixPath(overlay),
                        System.getProperty("gunyah.qemuBin", ""));
        File log = File.createTempFile("gunyah-qemu-", ".log");
        try {
            Process process;
            try { process = builder.redirectErrorStream(true).redirectOutput(log).start(); }
            catch (IOException unavailable) {
                if (required) throw unavailable;
                System.out.println("SKIP: QEMU shell unavailable: " + unavailable.getMessage());
                return;
            }
            try (OutputStream input = process.getOutputStream()) { input.write(script.getBytes(StandardCharsets.UTF_8)); }
            if (!process.waitFor(60, TimeUnit.SECONDS)) {
                process.destroyForcibly();
                throw new AssertionError("QEMU verification timed out");
            }
            String output = new String(Files.readAllBytes(log.toPath()), StandardCharsets.UTF_8);
            if (process.exitValue() == 77 && !required) {
                System.out.println("SKIP: Install qemu-utils in WSL/Unix to enable QEMU integration");
                return;
            }
            check(process.exitValue() == 0, "QEMU verification failed: " + output);
            check(output.contains("PASS: QEMU backing reads"), "QEMU completion marker missing: " + output);
            System.out.print(output);
        } finally { Files.deleteIfExists(log.toPath()); }
    }
    public static void main(String[] args) throws Exception {
        Path temporary = Files.createTempDirectory("gunyah-overlay-").toFile().getCanonicalFile().toPath();
        try {
            Path run = Files.createDirectory(temporary.resolve("run"));
            File base = raw(temporary, "base space 磁盘.raw", 1024 * 1024);
            byte[] original = Files.readAllBytes(base.toPath());
            File overlay = run.resolve("disk.qcow2").toFile();
            GunyahDiskOverlay.create(base, overlay);
            parse(base, overlay);
            check(Arrays.equals(original, Files.readAllBytes(base.toPath())), "Creator modified base");
            byte[] metadata = Files.readAllBytes(overlay.toPath());
            reject(() -> GunyahDiskOverlay.create(base, overlay));
            check(Arrays.equals(metadata, Files.readAllBytes(overlay.toPath())), "Existing overlay changed");
            reject(() -> GunyahDiskOverlay.create(base, base));
            check(Arrays.equals(original, Files.readAllBytes(base.toPath())), "Existing base overwritten");
            File next = run.resolve("next.qcow2").toFile();
            for (long size : new long[]{0, 511, 513, 1025}) {
                File bad = raw(temporary, "bad-" + size, size);
                reject(() -> GunyahDiskOverlay.create(bad, next));
                check(!next.exists(), "Validation left overlay behind");
            }
            File qcow = raw(temporary, "not-raw", 512);
            try (RandomAccessFile f = new RandomAccessFile(qcow, "rw")) { f.writeInt(0x514649fb); }
            reject(() -> GunyahDiskOverlay.create(qcow, next));
            reject(() -> GunyahDiskOverlay.create(temporary.toFile(), next));
            reject(() -> GunyahDiskOverlay.create(temporary.resolve("missing").toFile(), next));
            reject(() -> GunyahDiskOverlay.create(null, next));
            reject(() -> GunyahDiskOverlay.create(base, null));
            reject(() -> GunyahDiskOverlay.create(new File("relative.raw"), next));
            reject(() -> GunyahDiskOverlay.create(base, new File("relative.qcow2")));
            reject(() -> GunyahDiskOverlay.create(base, temporary.resolve("missing/disk.qcow2").toFile()));
            reject(() -> GunyahDiskOverlay.create(base, new File(run.toFile(), "../other.qcow2")));
            reject(() -> GunyahDiskOverlay.create(new File(base.getPath() + "\0"), next));
            for (long size : new long[]{512, 2 * 1024 * 1024}) {
                File valid = raw(temporary, "valid-" + size, size);
                File target = run.resolve("valid-" + size + ".qcow2").toFile();
                GunyahDiskOverlay.create(valid, target);
                parse(valid, target);
            }
            // CREATE_NEW + SPARSE avoids allocating a 128 GiB fixture on Windows;
            // seek/write also creates a hole on Unix. No large fixture is read into RAM.
            for (long size : new long[]{(1L << 29) + 512, 128L << 30, (128L << 30) + 512}) {
                Path sparse = temporary.resolve("sparse-" + size);
                try (java.nio.channels.SeekableByteChannel channel = Files.newByteChannel(sparse,
                        java.nio.file.StandardOpenOption.CREATE_NEW,
                        java.nio.file.StandardOpenOption.WRITE, java.nio.file.StandardOpenOption.SPARSE)) {
                    channel.position(size - 1);
                    channel.write(ByteBuffer.wrap(new byte[]{0}));
                }
                File target = run.resolve("sparse-" + size + ".qcow2").toFile();
                if (size > (128L << 30)) {
                    reject(() -> GunyahDiskOverlay.create(sparse.toFile(), target));
                    check(!target.exists(), "Oversize rejection created overlay");
                } else {
                    GunyahDiskOverlay.create(sparse.toFile(), target);
                    parse(sparse.toFile(), target);
                }
            }
            Path link = temporary.resolve("base-link");
            boolean linksAvailable = false;
            try { Files.createSymbolicLink(link, base.toPath()); linksAvailable = true; }
            catch (UnsupportedOperationException | IOException unavailable) {
                System.out.println("SKIP: Symlink creation unavailable: " + unavailable.getMessage());
            }
            if (linksAvailable) {
                reject(() -> GunyahDiskOverlay.create(link.toFile(), next));
                Path dangling = run.resolve("dangling.qcow2");
                Files.createSymbolicLink(dangling, temporary.resolve("missing"));
                reject(() -> GunyahDiskOverlay.create(base, dangling.toFile()));
                check(Files.isSymbolicLink(dangling), "Existing dangling link removed");
                Path directoryLink = temporary.resolve("run-link");
                Files.createSymbolicLink(directoryLink, run);
                reject(() -> GunyahDiskOverlay.create(base, directoryLink.resolve("new.qcow2").toFile()));
            }
            qemu(base, overlay, Arrays.asList(args).contains("--require-qemu"));
            check(Arrays.equals(original, Files.readAllBytes(base.toPath())), "Integration changed original base");
            check(Arrays.equals(metadata, Files.readAllBytes(overlay.toPath())), "Integration changed original overlay");
            System.out.println("PASS: GunyahDiskOverlay (" + checks + " checks)");
        } finally {
            try (java.util.stream.Stream<Path> files = Files.walk(temporary)) {
                for (Path path : files.sorted(Comparator.reverseOrder()).toArray(Path[]::new)) Files.delete(path);
            }
        }
    }
}
