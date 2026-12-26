package org.windowsios.android;

import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.zip.CRC32;

public final class DiskBrowserTest {
    private interface Failing { void run() throws Exception; }

    private static void rejected(Failing operation) throws Exception {
        try { operation.run(); throw new AssertionError("Unsafe disk operation accepted"); }
        catch (IOException | IllegalArgumentException expected) { assert expected.getMessage() != null; }
    }

    private static void put32(byte[] data, int offset, long value) {
        ByteBuffer.wrap(data, offset, 4).order(ByteOrder.LITTLE_ENDIAN).putInt((int)value);
    }
    private static void put64(byte[] data, int offset, long value) {
        ByteBuffer.wrap(data, offset, 8).order(ByteOrder.LITTLE_ENDIAN).putLong(value);
    }
    private static long crc(byte[] data, int length) {
        CRC32 crc = new CRC32();
        crc.update(data, 0, length);
        return crc.getValue();
    }
    private static void checksum(byte[] header) {
        put32(header, 16, 0);
        put32(header, 16, crc(header, 92));
    }
    private static void ntfsBoot(RandomAccessFile disk, long offset, long length) throws Exception {
        byte[] boot = new byte[512];
        System.arraycopy("NTFS    ".getBytes(StandardCharsets.US_ASCII), 0, boot, 3, 8);
        boot[12] = 2;
        boot[13] = 8;
        boot[510] = 0x55;
        boot[511] = (byte)0xaa;
        put64(boot, 40, length / 512 - 1);
        disk.seek(offset);
        disk.write(boot);
    }

    private static void gpt(Path image, int sector) throws Exception {
        try (RandomAccessFile disk = new RandomAccessFile(image.toFile(), "rw")) {
            long size = 32L << 20;
            disk.setLength(size);
            byte[] mbr = new byte[512];
            mbr[450] = (byte)0xee;
            put32(mbr, 454, 1);
            put32(mbr, 458, size / sector - 1);
            mbr[510] = 0x55;
            mbr[511] = (byte)0xaa;
            disk.write(mbr);
            byte[] table = new byte[16384];
            put32(table, 0, 0xc12a7328L);
            put64(table, 32, (1L << 20) / sector);
            put64(table, 40, (2L << 20) / sector - 1);
            put32(table, 128, 0xebd0a0a2L);
            put64(table, 160, (4L << 20) / sector);
            put64(table, 168, (24L << 20) / sector - 1);
            byte[] name = "Windows 系统".getBytes(StandardCharsets.UTF_16LE);
            System.arraycopy(name, 0, table, 184, name.length);
            put32(table, 256, 0xde94bba4L);
            put64(table, 288, (28L << 20) / sector);
            put64(table, 296, (30L << 20) / sector - 1);
            byte[] header = new byte[sector];
            System.arraycopy("EFI PART".getBytes(StandardCharsets.US_ASCII), 0, header, 0, 8);
            put32(header, 8, 0x10000);
            put32(header, 12, 92);
            put64(header, 24, 1);
            put64(header, 32, size / sector - 1);
            put64(header, 40, 2 + table.length / sector);
            put64(header, 48, size / sector - 2 - table.length / sector);
            put64(header, 72, 2);
            put32(header, 80, 128);
            put32(header, 84, 128);
            put32(header, 88, crc(table, table.length));
            checksum(header);
            disk.seek(sector);
            disk.write(header);
            disk.seek(2L * sector);
            disk.write(table);
            byte[] secondary = header.clone();
            put64(secondary, 24, size / sector - 1);
            put64(secondary, 32, 1);
            put64(secondary, 72, size / sector - 1 - table.length / sector);
            checksum(secondary);
            disk.seek(size - sector - table.length);
            disk.write(table);
            disk.seek(size - sector);
            disk.write(secondary);
            ntfsBoot(disk, 4L << 20, 20L << 20);
        }
    }

    private static byte[] digest(Path path) throws Exception {
        MessageDigest digest = MessageDigest.getInstance("SHA-256");
        try (java.io.InputStream input = Files.newInputStream(path)) {
            byte[] buffer = new byte[1 << 20];
            int count;
            while ((count = input.read(buffer)) != -1) digest.update(buffer, 0, count);
        }
        return digest.digest();
    }

    public static void main(String[] arguments) throws Exception {
        Path directory = Files.createTempDirectory("offline-disk-test-");
        try {
            for (int sector : new int[]{512, 4096}) {
                Path image = directory.resolve("gpt-" + sector + ".img");
                gpt(image, sector);
                ArrayList<PartitionTable.Partition> partitions = PartitionTable.read(image.toFile());
                assert partitions.size() == 3;
                assert partitions.get(1).name.contains("Windows 系统");
                assert partitions.get(1).offset == 4L << 20;
                assert "NTFS".equals(partitions.get(1).filesystem);
                assert DiskResize.maximum(image.toFile(), partitions.get(1)) == 24L << 20;
                DiskResize.expand(image.toFile(), 64L << 20);
                assert Files.size(image) == 64L << 20;
                assert PartitionTable.read(image.toFile()).get(1).length == 20L << 20;
                assert DiskResize.maximum(image.toFile(), partitions.get(1)) == 24L << 20;
                DiskResize.resizeTable(image.toFile(), partitions.get(1), 24L << 20);
                assert PartitionTable.read(image.toFile()).get(1).length == 24L << 20;
                PartitionTable.Partition current = PartitionTable.read(image.toFile()).get(1);
                assert DiskResize.maximum(image.toFile(), current) == 24L << 20;
                try (RandomAccessFile disk = new RandomAccessFile(image.toFile(), "rw")) {
                    disk.seek(sector + 40);
                    disk.write(99);
                }
                rejected(() -> PartitionTable.read(image.toFile()));
            }
            Path image = directory.resolve("transaction.img");
            gpt(image, 512);
            byte[] original = digest(image);
            PartitionTable.Partition partition = PartitionTable.read(image.toFile()).get(1);
            DiskResize.Copy copy = (source, destination) -> Files.copy(source.toPath(), destination.toPath());
            DiskResize.Resizer resize = (offset, available, target, check) -> {
                if (!check) {
                    try (RandomAccessFile disk = new RandomAccessFile(image.toFile(), "rw")) {
                        try { ntfsBoot(disk, offset, target); }
                        catch (Exception failure) { throw new IOException(failure); }
                    }
                }
            };
            DiskResize.resize(image.toFile(), partition, 16L << 20, copy, resize);
            assert PartitionTable.read(image.toFile()).get(1).length == 16L << 20;
            assert !DiskResize.pending(image.toFile()).exists();
            assert Arrays.equals(original, digest(DiskResize.backup(image.toFile()).toPath()));
            try (RandomAccessFile disk = new RandomAccessFile(image.toFile(), "r")) {
                byte[] primary = new byte[512], backup = new byte[512];
                disk.seek(4L << 20);
                disk.readFully(primary);
                disk.seek((4L << 20) + (16L << 20) - 512);
                disk.readFully(backup);
                assert Arrays.equals(primary, backup);
            }
            DiskResize.restore(image.toFile());
            assert Arrays.equals(original, digest(image));
            DiskResize.resize(image.toFile(), partition, 24L << 20, copy, resize);
            assert PartitionTable.read(image.toFile()).get(1).length == 24L << 20;
            DiskResize.restore(image.toFile());
            rejected(() -> DiskResize.resize(image.toFile(), partition, 26L << 20, copy, resize));
            rejected(() -> DiskResize.resize(image.toFile(), partition, 16L << 20, copy,
                (offset, available, target, check) -> {
                    if (!check) {
                        try (RandomAccessFile disk = new RandomAccessFile(image.toFile(), "rw")) { disk.write(42); }
                        throw new IOException("Simulated interrupted filesystem resize");
                    }
                }));
            assert Arrays.equals(original, digest(image));
            assert !DiskResize.pending(image.toFile()).exists();
            rejected(() -> DiskResize.resize(image.toFile(), partition, 24L << 20, copy,
                (offset, available, target, check) -> {
                    if (!check) throw new IOException("Simulated failure after GPT expansion");
                }));
            assert Arrays.equals(original, digest(image));
            assert !DiskResize.pending(image.toFile()).exists();
            rejected(() -> DiskResize.resize(image.toFile(), partition, 16L << 20, copy,
                (offset, available, target, check) -> { throw new IOException("Unsafe volume during preflight"); }));
            assert Arrays.equals(original, digest(image));
            assert !DiskResize.backup(image.toFile()).exists();
            rejected(() -> DiskResize.resize(image.toFile(), partition, 16L << 20,
                (source, destination) -> { throw new IOException("No free space for backup"); }, resize));
            assert Arrays.equals(original, digest(image));
            Files.copy(image, DiskResize.backup(image.toFile()).toPath());
            Files.write(DiskResize.pending(image.toFile()).toPath(), new byte[]{1});
            try (RandomAccessFile disk = new RandomAccessFile(image.toFile(), "rw")) { disk.write(99); }
            DiskResize.restore(image.toFile());
            assert Arrays.equals(original, digest(image));

            Path mbr = directory.resolve("mbr.img");
            try (RandomAccessFile disk = new RandomAccessFile(mbr.toFile(), "rw")) {
                disk.setLength(32L << 20);
                byte[] boot = new byte[512];
                boot[450] = 7;
                put32(boot, 454, 2048);
                put32(boot, 458, 32768);
                boot[510] = 0x55; boot[511] = (byte)0xaa;
                disk.write(boot);
                ntfsBoot(disk, 1L << 20, 16L << 20);
            }
            assert PartitionTable.read(mbr.toFile()).size() == 1;
            DiskResize.expand(mbr.toFile(), 64L << 20);
            DiskResize.resizeTable(mbr.toFile(), PartitionTable.read(mbr.toFile()).get(0), 20L << 20);
            assert PartitionTable.read(mbr.toFile()).get(0).length == 20L << 20;
            try (RandomAccessFile disk = new RandomAccessFile(mbr.toFile(), "rw")) {
                disk.seek(458);
                byte[] invalid = new byte[4]; put32(invalid, 0, 0xffffffffL); disk.write(invalid);
            }
            rejected(() -> PartitionTable.read(mbr.toFile()));
            Path blank = directory.resolve("blank.img");
            DiskImages.createBlank(blank.toFile(), 1 << 20);
            assert PartitionTable.read(blank.toFile()).isEmpty();
            DiskResize.expand(blank.toFile(), 2 << 20);
            assert Files.size(blank) == 2 << 20;
            assert "/Windows/Minidump".equals(DiskPath.child("/Windows", "Minidump"));
            assert "/".equals(DiskPath.parent("/Windows"));
            assert "/测试😀.bin".equals(DiskPath.child("/", "测试😀.bin"));
            for (String name : new String[]{"", "..", ".", "../x", "a/b", "a\\b", "a:b", "a\0b", "a.", "a ", "CON", "LPT1.txt"})
                rejected(() -> DiskPath.child("/", name));
            System.out.println("PASS: GPT 512/4096, CRC and range checks, MBR, expansion, NTFS partition bounds, backup boot sector, rollback and Unicode paths");
        } finally {
            try (java.util.stream.Stream<Path> files = Files.list(directory)) {
                for (Path file : (Iterable<Path>)files::iterator) Files.deleteIfExists(file);
            }
            Files.delete(directory);
        }
    }
}
