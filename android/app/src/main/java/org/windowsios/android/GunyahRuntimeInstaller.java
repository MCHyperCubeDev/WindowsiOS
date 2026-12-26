package org.windowsios.android;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.FileVisitResult;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.SimpleFileVisitor;
import java.nio.file.attribute.BasicFileAttributes;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/** Installs a verified user-space runtime; never executes its contents. Java 8 / Android API 28. */
final class GunyahRuntimeInstaller {
    private static final String BINARY = "usr/bin/crosvm";
    private static final String FIRMWARE = "usr/share/droidvm/edk2-gunyah.fd";
    private static final int MAX_FILES = 128;
    private static final long MAX_FILE_BYTES = 96L << 20, MAX_TOTAL_BYTES = 256L << 20;

    private GunyahRuntimeInstaller() { }

    /**
     * Consumes and closes zip, including on failure. expectedSha256 must come from the trusted,
     * independently verified manifest, not from inside the archive. Only its exact file names
     * are accepted (directory entries are unnecessary and rejected). The target must not exist;
     * its existing parent must be app-private and protected from concurrent modification.
     */
    static void install(InputStream zip, File target, Map<String, String> expectedSha256)
            throws IOException {
        if (zip == null) throw new IOException("Missing runtime archive");
        try (ZipInputStream archive = new ZipInputStream(zip)) {
            Map<String, String> expected = validateManifest(expectedSha256);
            File destination = checkedTarget(target);
            File parent = destination.getParentFile();
            if (exists(destination)) throw new IOException("Runtime target already exists");
            File stage = new File(parent, ".gunyah-stage-" + UUID.randomUUID());
            // mkdir, rather than mkdirs, atomically claims only this new sibling directory.
            if (!stage.mkdir()) throw new IOException("Could not create fresh runtime staging directory");
            try {
                privatePermissions(stage, true, false);
                Set<String> seen = new HashSet<>();
                long total = 0;
                byte[] buffer = new byte[32768];
                ZipEntry entry;
                while ((entry = archive.getNextEntry()) != null) {
                    String name = entry.getName();
                    if (!allowed(name) || entry.isDirectory() || !expected.containsKey(name))
                        throw new IOException("Unexpected runtime entry: " + name);
                    if (!seen.add(name)) throw new IOException("Duplicate runtime entry: " + name);
                    if (seen.size() > MAX_FILES || entry.getSize() > MAX_FILE_BYTES)
                        throw new IOException("Runtime archive exceeds file limit");
                    File output = new File(stage, name);
                    createParents(stage, output.getParentFile());
                    if (!output.createNewFile()) throw new IOException("Runtime file already exists");
                    // ZIP Unix attributes are deliberately not restored: even symlink entries
                    // become fresh regular files, containing only the verified manifest bytes.
                    privatePermissions(output, false, false);
                    MessageDigest digest = sha256();
                    long length = 0;
                    try (FileOutputStream stream = new FileOutputStream(output)) {
                        int count;
                        while ((count = archive.read(buffer)) != -1) {
                            length += count;
                            total += count;
                            if (length > MAX_FILE_BYTES || total > MAX_TOTAL_BYTES)
                                throw new IOException("Runtime archive exceeds byte limit");
                            digest.update(buffer, 0, count);
                            stream.write(buffer, 0, count);
                        }
                    }
                    if (length == 0 || !hex(digest.digest()).equals(expected.get(name)))
                        throw new IOException("Runtime SHA-256 mismatch or empty file: " + name);
                    archive.closeEntry();
                }
                if (!seen.equals(expected.keySet())) throw new IOException("Missing required runtime files");
                privatePermissions(new File(stage, BINARY), false, true);
                if (!ready(stage)) throw new IOException("Incomplete runtime layout");
                // A failing caller-stream close must occur before publishing the directory.
                archive.close();
                // Same-parent directory rename publishes a complete runtime in one operation.
                // Recheck because renameTo may replace existing empty directories on Unix.
                if (exists(destination) || !stage.renameTo(destination))
                    throw new IOException("Could not publish runtime; target must remain absent");
            } catch (IOException | RuntimeException | Error failure) {
                try { cleanup(stage, parent); }
                catch (IOException cleanupFailure) { failure.addSuppressed(cleanupFailure); }
                throw failure;
            }
        }
    }

    /** Structural readiness only; authenticity is established by install's external manifest. */
    static boolean ready(File target) {
        try {
            File root = checkedTarget(target);
            if (!Files.isDirectory(root.toPath(), LinkOption.NOFOLLOW_LINKS)) return false;
            final Set<String> files = new HashSet<>();
            final long[] total = {0};
            Files.walkFileTree(root.toPath(), new SimpleFileVisitor<Path>() {
                @Override public FileVisitResult preVisitDirectory(Path directory, BasicFileAttributes attrs)
                        throws IOException {
                    String name = root.toPath().relativize(directory).toString().replace(File.separatorChar, '/');
                    if (!name.isEmpty() && !allowedDirectory(name)) throw new IOException("Unexpected directory");
                    return FileVisitResult.CONTINUE;
                }
                @Override public FileVisitResult visitFile(Path path, BasicFileAttributes attrs)
                        throws IOException {
                    String name = root.toPath().relativize(path).toString().replace(File.separatorChar, '/');
                    if (!attrs.isRegularFile() || !allowed(name) || attrs.size() <= 0
                            || attrs.size() > MAX_FILE_BYTES || !Files.isReadable(path))
                        throw new IOException("Invalid runtime file");
                    files.add(name);
                    total[0] += attrs.size();
                    if (files.size() > MAX_FILES || total[0] > MAX_TOTAL_BYTES)
                        throw new IOException("Runtime exceeds limit");
                    return FileVisitResult.CONTINUE;
                }
            });
            return files.contains(BINARY) && files.contains(FIRMWARE)
                    && files.stream().anyMatch(name -> name.startsWith("usr/lib/"))
                    && new File(root, BINARY).canExecute();
        } catch (IOException | RuntimeException failure) { return false; }
    }

    private static Map<String, String> validateManifest(Map<String, String> manifest) throws IOException {
        if (manifest == null || manifest.isEmpty() || manifest.size() > MAX_FILES)
            throw new IOException("Invalid runtime manifest size");
        Map<String, String> copy = new HashMap<>();
        for (Map.Entry<String, String> item : manifest.entrySet()) {
            if (!allowed(item.getKey()) || item.getValue() == null
                    || !item.getValue().matches("[0-9a-fA-F]{64}"))
                throw new IOException("Invalid runtime manifest entry");
            copy.put(item.getKey(), item.getValue().toLowerCase(Locale.ROOT));
        }
        if (!copy.containsKey(BINARY) || !copy.containsKey(FIRMWARE)
                || !copy.keySet().stream().anyMatch(name -> name.startsWith("usr/lib/")))
            throw new IOException("Incomplete runtime manifest");
        return copy;
    }

    private static boolean cleanName(String name) {
        if (name == null || name.isEmpty() || name.startsWith("/") || name.indexOf('\\') >= 0
                || name.indexOf(':') >= 0) return false;
        for (int i = 0; i < name.length(); i++)
            if (Character.isISOControl(name.charAt(i)) || Character.isSurrogate(name.charAt(i))) return false;
        String lower = name.toLowerCase(Locale.ROOT);
        if (lower.contains("modules")) return false;
        for (String segment : lower.split("/", -1))
            if (segment.isEmpty() || segment.equals(".") || segment.equals("..")
                    || segment.startsWith("magisk") || segment.startsWith("busybox")) return false;
        return true;
    }

    private static boolean allowed(String name) {
        if (!cleanName(name)) return false;
        if (name.equals(BINARY) || name.equals(FIRMWARE)) return true;
        return name.startsWith("usr/lib/") && name.substring(8).matches("[A-Za-z0-9_+.-]+\\.so(?:\\.[0-9]+)*");
    }

    private static boolean allowedDirectory(String name) {
        return cleanName(name) && (name.equals("usr") || name.equals("usr/bin")
                || name.equals("usr/lib") || name.equals("usr/share")
                || name.equals("usr/share/droidvm"));
    }

    private static File checkedTarget(File target) throws IOException {
        if (target == null || !target.isAbsolute() || target.getParentFile() == null
                || !target.equals(target.getAbsoluteFile()) || target.getName().isEmpty()
                || target.getName().equals(".") || target.getName().equals(".."))
            throw new IOException("Runtime target must be an absolute child path");
        for (File current = target; current != null; current = current.getParentFile()) {
            if (Files.isSymbolicLink(current.toPath())) throw new IOException("Symlink in runtime path");
            if (current.getName().equals(".") || current.getName().equals(".."))
                throw new IOException("Noncanonical runtime path");
        }
        File parent = target.getParentFile();
        if (!parent.isDirectory()) throw new IOException("Missing runtime parent directory");
        return new File(parent.getCanonicalFile(), target.getName());
    }

    private static boolean exists(File file) {
        return Files.exists(file.toPath(), LinkOption.NOFOLLOW_LINKS);
    }

    private static void createParents(File root, File directory) throws IOException {
        if (directory.equals(root)) return;
        createParents(root, directory.getParentFile());
        if (!exists(directory)) {
            if (!directory.mkdir()) throw new IOException("Could not create runtime directory");
            privatePermissions(directory, true, false);
        } else if (!Files.isDirectory(directory.toPath(), LinkOption.NOFOLLOW_LINKS)) {
            throw new IOException("Runtime parent is not a directory");
        }
    }

    private static void privatePermissions(File file, boolean directory, boolean executable) throws IOException {
        if (!file.setReadable(false, false) || !file.setWritable(false, false)
                || !file.setExecutable(false, false) || !file.setReadable(true, true)
                || !file.setWritable(true, true) || ((directory || executable) && !file.setExecutable(true, true)))
            throw new IOException("Could not set private runtime permissions");
    }

    private static MessageDigest sha256() {
        try { return MessageDigest.getInstance("SHA-256"); }
        catch (NoSuchAlgorithmException impossible) { throw new AssertionError(impossible); }
    }

    private static String hex(byte[] digest) {
        StringBuilder text = new StringBuilder(64);
        for (byte value : digest) text.append(String.format(Locale.ROOT, "%02x", value & 255));
        return text.toString();
    }

    private static void cleanup(File stage, File parent) throws IOException {
        if (!stage.getName().startsWith(".gunyah-stage-")
                || !stage.getParentFile().getCanonicalFile().equals(parent.getCanonicalFile())
                || !stage.getCanonicalFile().equals(stage.getAbsoluteFile()))
            throw new IOException("Staging cleanup path changed");
        if (!exists(stage)) return;
        // Default walkFileTree does not follow links, including links substituted during failure.
        Files.walkFileTree(stage.toPath(), new SimpleFileVisitor<Path>() {
            @Override public FileVisitResult visitFile(Path path, BasicFileAttributes attrs) throws IOException {
                Files.delete(path);
                return FileVisitResult.CONTINUE;
            }
            @Override public FileVisitResult postVisitDirectory(Path path, IOException failure) throws IOException {
                if (failure != null) throw failure;
                Files.delete(path);
                return FileVisitResult.CONTINUE;
            }
        });
    }
}
