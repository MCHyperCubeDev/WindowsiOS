package org.windowsios.android;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.attribute.BasicFileAttributes;

/** Minimal empty QCOW2 v3 overlay for crosvm --block path=disk.qcow2.
 * The caller supplies an existing app-private run directory and owns its lifetime.
 * Guest block reads and writes belong to crosvm; this class only creates metadata.
 */
final class GunyahDiskOverlay {
    private static final int CLUSTER = 65536;
    private static final long MAX_SIZE = 128L * 1024 * 1024 * 1024;
    private GunyahDiskOverlay() { }

    static void create(File rawBacking, File overlay) throws IOException {
        File base = canonical(rawBacking);
        File target = canonical(overlay);
        if (!Files.isRegularFile(base.toPath(), LinkOption.NOFOLLOW_LINKS) || !base.canRead())
            throw new IOException("Backing must be a readable regular raw file");
        if (!Files.isDirectory(target.getParentFile().toPath(), LinkOption.NOFOLLOW_LINKS))
            throw new IOException("Overlay run directory must already exist");
        if (Files.exists(target.toPath(), LinkOption.NOFOLLOW_LINKS))
            throw new IOException("Overlay already exists");
        byte[] backingName;
        try {
            ByteBuffer encoded = StandardCharsets.UTF_8.newEncoder()
                    .onMalformedInput(CodingErrorAction.REPORT)
                    .onUnmappableCharacter(CodingErrorAction.REPORT)
                    .encode(java.nio.CharBuffer.wrap(base.getPath()));
            backingName = new byte[encoded.remaining()];
            encoded.get(backingName);
        } catch (CharacterCodingException invalid) {
            throw new IOException("Invalid UTF-8 backing path", invalid);
        }
        if (backingName.length == 0 || backingName.length > 4096)
            throw new IOException("Backing path exceeds 4096 UTF-8 bytes");
        long size;
        try (RandomAccessFile source = new RandomAccessFile(base, "r")) {
            size = source.length();
            if (size < 512 || size > MAX_SIZE || size % 512 != 0)
                throw new IOException("Raw size must be 512..128 GiB and sector aligned");
            if (source.readInt() == 0x514649fb)
                throw new IOException("Backing must be raw, not QCOW");
        }
        int l1Size = (int) ((size + (1L << 29) - 1) / (1L << 29));
        byte[] metadata = new byte[4 * CLUSTER];
        ByteBuffer header = ByteBuffer.wrap(metadata).order(ByteOrder.BIG_ENDIAN);
        header.putInt(0x514649fb).putInt(3);
        header.putLong(128).putInt(backingName.length).putInt(16).putLong(size);
        header.putInt(0).putInt(l1Size).putLong(3L * CLUSTER);
        header.putLong(CLUSTER).putInt(1).putInt(0).putLong(0);
        header.putLong(0).putLong(0).putLong(0).putInt(4).putInt(104);
        header.putInt(0xe2792aca).putInt(3).put(new byte[]{'r', 'a', 'w'});
        // Zero padding through byte 119, followed by the 8-byte end extension.
        header.position(128);
        header.put(backingName);
        header.putLong(CLUSTER, 2L * CLUSTER);
        for (int i = 0; i < 4; i++) header.putShort(2 * CLUSTER + 2 * i, (short) 1);
        // All L1 entries remain zero: guest reads fall through to the raw backing.
        if (!target.createNewFile()) throw new IOException("Overlay already exists");
        Object key = null;
        boolean completed = false;
        try {
            key = Files.readAttributes(target.toPath(), BasicFileAttributes.class,
                    LinkOption.NOFOLLOW_LINKS).fileKey();
            if (!sameCreatedFile(target, key)) throw new IOException("Overlay path changed");
            try (RandomAccessFile output = new RandomAccessFile(target, "rw")) {
                output.write(metadata);
                output.setLength(metadata.length);
                output.getFD().sync();
            }
            if (!sameCreatedFile(target, key)) throw new IOException("Overlay path changed");
            completed = true;
        } finally {
            // Never remove a pre-existing target or a replacement symlink/file.
            if (!completed && sameCreatedFile(target, key)) Files.deleteIfExists(target.toPath());
        }
    }

    private static File canonical(File file) throws IOException {
        if (file == null || !file.isAbsolute() || file.getPath().indexOf('\0') >= 0)
            throw new IOException("Absolute canonical path required");
        File canonical = file.getCanonicalFile();
        if (!canonical.equals(file.getAbsoluteFile()) || Files.isSymbolicLink(file.toPath()))
            throw new IOException("Canonical path without symlinks required");
        return canonical;
    }

    private static boolean sameCreatedFile(File target, Object key) throws IOException {
        if (!target.equals(target.getCanonicalFile()) ||
                !Files.isRegularFile(target.toPath(), LinkOption.NOFOLLOW_LINKS)) return false;
        Object current = Files.readAttributes(target.toPath(), BasicFileAttributes.class,
                LinkOption.NOFOLLOW_LINKS).fileKey();
        return key == null ? current == null : key.equals(current);
    }
}
