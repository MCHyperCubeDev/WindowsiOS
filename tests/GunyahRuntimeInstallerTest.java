package org.windowsios.android;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.zip.CRC32;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/** Standalone Java 8 tests; no Android or external test dependencies. */
public final class GunyahRuntimeInstallerTest {
    private static int checks;
    private static final String BINARY = "usr/bin/crosvm";
    private static final String FIRMWARE = "usr/share/droidvm/edk2-gunyah.fd";
    private static final byte[] CONTENT = "verified test fixture".getBytes(StandardCharsets.UTF_8);

    private static void check(boolean condition, String message) {
        checks++;
        if (!condition) throw new AssertionError(message);
    }

    private static Map<String, byte[]> files() {
        Map<String, byte[]> files = new LinkedHashMap<>();
        files.put(BINARY, CONTENT);
        files.put("usr/lib/libglib-2.0.so", CONTENT);
        files.put("usr/lib/libfixture.so.1", CONTENT);
        files.put(FIRMWARE, CONTENT);
        return files;
    }

    private static Map<String, String> manifest(Map<String, byte[]> files) throws Exception {
        Map<String, String> expected = new LinkedHashMap<>();
        for (Map.Entry<String, byte[]> item : files.entrySet()) {
            StringBuilder hex = new StringBuilder();
            for (byte value : MessageDigest.getInstance("SHA-256").digest(item.getValue()))
                hex.append(String.format("%02x", value & 255));
            expected.put(item.getKey(), hex.toString());
        }
        return expected;
    }

    private static byte[] zip(Map<String, byte[]> files, boolean stored) throws IOException {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        try (ZipOutputStream archive = new ZipOutputStream(bytes)) {
            for (Map.Entry<String, byte[]> item : files.entrySet()) {
                ZipEntry entry = new ZipEntry(item.getKey());
                if (stored) {
                    CRC32 crc = new CRC32(); crc.update(item.getValue());
                    entry.setMethod(ZipEntry.STORED);
                    entry.setSize(item.getValue().length);
                    entry.setCompressedSize(item.getValue().length);
                    entry.setCrc(crc.getValue());
                }
                archive.putNextEntry(entry);
                archive.write(item.getValue());
                archive.closeEntry();
            }
        }
        return bytes.toByteArray();
    }

    private static final class TrackedInput extends ByteArrayInputStream {
        boolean closed;
        TrackedInput(byte[] bytes) { super(bytes); }
        @Override public void close() { closed = true; }
    }

    private static void reject(Path parent, byte[] archive, Map<String, String> expected) throws Exception {
        File target = parent.resolve("runtime").toFile();
        TrackedInput input = new TrackedInput(archive);
        try {
            GunyahRuntimeInstaller.install(input, target, expected);
            throw new AssertionError("Accepted invalid runtime archive");
        } catch (IOException expectedFailure) { checks++; }
        check(input.closed, "Failed install left input open");
        check(!target.exists(), "Failed install published a target");
        try (java.util.stream.Stream<Path> children = Files.list(parent)) {
            check(!children.anyMatch(path -> path.getFileName().toString().startsWith(".gunyah-stage-")),
                    "Failed install leaked staging files");
        }
    }

    private static void replace(byte[] data, String from, String to) {
        byte[] old = from.getBytes(StandardCharsets.UTF_8), replacement = to.getBytes(StandardCharsets.UTF_8);
        if (old.length != replacement.length) throw new AssertionError("Replacement length");
        for (int i = 0; i <= data.length - old.length; i++) {
            boolean matches = true;
            for (int j = 0; j < old.length; j++) if (data[i + j] != old[j]) matches = false;
            if (matches) System.arraycopy(replacement, 0, data, i, old.length);
        }
    }

    public static void main(String[] args) throws Exception {
        Path parent = Files.createTempDirectory("gunyah-installer-").toRealPath();
        try {
            Map<String, byte[]> files = files();
            Map<String, String> expected = manifest(files);
            byte[] archive = zip(files, false);
            File target = parent.resolve("valid").toFile();
            check(!GunyahRuntimeInstaller.ready(target), "Absent runtime ready");
            TrackedInput input = new TrackedInput(archive);
            GunyahRuntimeInstaller.install(input, target, expected);
            check(input.closed, "Successful install left input open");
            check(GunyahRuntimeInstaller.ready(target), "Verified runtime not ready");
            check(Arrays.equals(Files.readAllBytes(new File(target, BINARY).toPath()), CONTENT), "Binary bytes changed");
            if (Files.getFileStore(parent).supportsFileAttributeView("posix")) {
                try (java.util.stream.Stream<Path> entries = Files.walk(target.toPath())) {
                    for (Path path : entries.toArray(Path[]::new)) {
                        String mode = Files.isDirectory(path) || path.equals(new File(target, BINARY).toPath())
                                ? "rwx------" : "rw-------";
                        check(Files.getPosixFilePermissions(path).equals(
                                java.nio.file.attribute.PosixFilePermissions.fromString(mode)),
                                "Runtime permission mismatch: " + path);
                    }
                }
                Path link = parent.resolve("linked-parent");
                Files.createSymbolicLink(link, parent);
                try {
                    GunyahRuntimeInstaller.install(new ByteArrayInputStream(archive),
                            link.resolve("runtime").toFile(), expected);
                    throw new AssertionError("Accepted symlink ancestor");
                } catch (IOException expectedFailure) { checks++; }
                check(!GunyahRuntimeInstaller.ready(link.resolve("valid").toFile()), "Symlink root accepted");
                Files.delete(link);
            }
            try {
                GunyahRuntimeInstaller.install(new ByteArrayInputStream(archive), target, expected);
                throw new AssertionError("Replaced existing runtime");
            } catch (IOException expectedFailure) { checks++; }
            check(GunyahRuntimeInstaller.ready(target), "Existing runtime damaged");

            Map<String, String> wrong = new LinkedHashMap<>(expected);
            wrong.put(BINARY, String.join("", java.util.Collections.nCopies(64, "0")));
            reject(parent, archive, wrong);
            Map<String, byte[]> missing = files(); missing.remove(FIRMWARE);
            reject(parent, zip(missing, false), expected);
            Map<String, byte[]> empty = files(); empty.put(FIRMWARE, new byte[0]);
            reject(parent, zip(empty, false), manifest(empty));
            reject(parent, archive, java.util.Collections.emptyMap());
            for (String bad : new String[]{"../escape", "/absolute", "C:/absolute", "usr\\lib\\evil.so",
                    "usr/lib/../escape", "usr/lib//empty.so", "usr/lib/./dot.so",
                    "usr/lib/control\n.so", "usr/lib/modules.so", "usr/lib/MAGISKinit.so",
                    "usr/lib/busybox.so", "usr/lib/sub/evil.so", "usr/bin/sh", "usr/lib/"}) {
                Map<String, byte[]> extra = files(); extra.put(bad, CONTENT);
                reject(parent, zip(extra, false), expected);
                // A malicious manifest must not expand the installer's permitted namespace.
                reject(parent, zip(extra, false), manifest(extra));
            }
            // Legacy QEMU archives are rejected even when supplied with matching legacy hashes.
            Map<String, byte[]> legacy = new LinkedHashMap<>();
            legacy.put("usr/bin/qemu-system-aarch64", CONTENT);
            legacy.put("usr/share/droidvm/edk2-qemu.fd", CONTENT);
            legacy.put("usr/share/qemu/keymaps/en-us", CONTENT);
            legacy.put("usr/lib/libglib-2.0.so", CONTENT);
            reject(parent, zip(legacy, false), expected);
            reject(parent, zip(legacy, false), manifest(legacy));
            for (String bad : new String[]{"usr/lib/gunyah.ko", "usr/lib/gunyah.ko.xz",
                    "usr/lib/modules/gunyah.ko", "usr/bin/magisk", "usr/lib/magisk.so",
                    "usr/share/droidvm/edk2-gunyah-vars.fd", "usr/share/qemu/efi-virtio.rom",
                    "usr/bin/qemu-system-aarch64", "usr/share/droidvm/edk2-qemu.fd"}) {
                Map<String, byte[]> extra = files(); extra.put(bad, CONTENT);
                reject(parent, zip(extra, false), expected);
                reject(parent, zip(extra, false), manifest(extra));
            }
            for (String required : new String[]{BINARY, FIRMWARE, "libraries"}) {
                Map<String, byte[]> incomplete = files();
                if (required.equals("libraries")) incomplete.keySet().removeIf(name -> name.startsWith("usr/lib/"));
                else incomplete.remove(required);
                reject(parent, zip(incomplete, false), manifest(incomplete));
            }
            check(!Files.exists(parent.getParent().resolve("escape")), "Traversal escaped parent");
            Map<String, byte[]> duplicate = files();
            duplicate.put("usr/lib/libfixture.so.2", CONTENT);
            byte[] duplicateZip = zip(duplicate, false);
            replace(duplicateZip, "usr/lib/libfixture.so.2", "usr/lib/libfixture.so.1");
            reject(parent, duplicateZip, expected);
            byte[] oversized = zip(files, true);
            // First local header's declared uncompressed size: 96 MiB + 1; no large allocation/write.
            int size = (96 << 20) + 1;
            for (int i = 0; i < 4; i++) oversized[22 + i] = (byte) (size >>> (8 * i));
            reject(parent, oversized, expected);
            Map<String, byte[]> tooMany = files();
            for (int i = 0; i < 125; i++) tooMany.put("usr/lib/libdata-" + i + ".so", CONTENT);
            reject(parent, zip(tooMany, false), manifest(tooMany));
            Files.write(new File(target, "usr/lib/libextra.so").toPath(), new byte[0]);
            check(!GunyahRuntimeInstaller.ready(target), "Empty runtime file accepted");
            Files.delete(new File(target, "usr/lib/libextra.so").toPath());
            Files.write(new File(target, "usr/lib/busybox.so").toPath(), CONTENT);
            check(!GunyahRuntimeInstaller.ready(target), "Forbidden added file accepted");
            check(!GunyahRuntimeInstaller.ready(new File("relative")), "Relative runtime accepted");
            System.out.println("PASS: Gunyah runtime installer (" + checks + " checks)");
        } finally {
            try (java.util.stream.Stream<Path> paths = Files.walk(parent)) {
                for (Path path : paths.sorted(java.util.Comparator.reverseOrder()).toArray(Path[]::new))
                    Files.delete(path);
            }
        }
    }
}
