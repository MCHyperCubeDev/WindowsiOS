package org.windowsios.android;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.zip.CRC32;

final class DiskResize {
    interface Copy { void run(File source, File destination) throws IOException; }
    interface Resizer { void run(long offset, long available, long target, boolean check) throws IOException; }

    static File backup(File image) { return new File(image.getPath() + ".before-resize"); }
    static File pending(File image) { return new File(image.getPath() + ".resize-pending"); }

    static void restore(File image) throws IOException {
        File backup = backup(image);
        if (!backup.isFile()) throw new IOException("调整中断，但找不到完整备份。请保留现有磁盘和日志，暂时不要启动虚拟机。");
        PartitionTable.read(backup);
        Files.move(backup.toPath(), image.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
        Files.deleteIfExists(pending(image).toPath());
    }

    static void expand(File image, long bytes) throws IOException {
        PartitionTable.read(image);
        try (RandomAccessFile disk = new RandomAccessFile(image, "rw")) {
            long originalLength = disk.length();
            if (bytes <= originalLength || bytes % 512 != 0) throw new IOException("新容量必须大于当前容量，并且按扇区对齐。");
            byte[] mbr = read(disk, 0, 512);
            byte[] originalMbr = mbr.clone();
            Gpt gpt = gpt(disk);
            if (gpt == null && ((mbr[510] & 255) != 0x55 || (mbr[511] & 255) != 0xaa)) {
                for (byte value : mbr) if (value != 0) throw new IOException("无法识别磁盘格式，只支持 RAW 硬盘扩容。");
            }
            if (gpt != null && bytes % gpt.sector != 0) throw new IOException("新容量必须按 GPT 扇区大小对齐。");
            byte[] originalHeader = gpt == null ? null : gpt.header.clone();
            try {
                disk.setLength(bytes);
                if (gpt != null) {
                    long lastSector = bytes / gpt.sector - 1;
                    long tableSectors = (gpt.table.length + gpt.sector - 1L) / gpt.sector;
                    put64(gpt.header, 32, lastSector);
                    put64(gpt.header, 48, lastSector - tableSectors - 1);
                    writeGpt(disk, gpt);
                    for (int entry = 446; entry < 510; entry += 16) {
                        if ((mbr[entry + 4] & 255) == 0xee) put32(mbr, entry + 12, Math.min(lastSector, 0xffffffffL));
                    }
                    disk.seek(0);
                    disk.write(mbr);
                }
                disk.getFD().sync();
                PartitionTable.read(image);
            } catch (IOException | RuntimeException failure) {
                try {
                    disk.setLength(originalLength);
                    if (originalHeader != null) {
                        System.arraycopy(originalHeader, 0, gpt.header, 0, originalHeader.length);
                        writeGpt(disk, gpt);
                    }
                    disk.seek(0);
                    disk.write(originalMbr);
                    disk.getFD().sync();
                } catch (IOException rollback) { failure.addSuppressed(rollback); }
                throw failure;
            }
        }
    }

    static long maximum(File image, PartitionTable.Partition partition) throws IOException {
        ArrayList<PartitionTable.Partition> partitions = PartitionTable.read(image);
        try (RandomAccessFile disk = new RandomAccessFile(image, "r")) {
            Gpt gpt = gpt(disk);
            long end = gpt == null ? Math.min(disk.length(), 0x100000000L * 512) :
                Math.multiplyExact(get64(gpt.header, 48) + 1, gpt.sector);
            boolean found = false;
            for (PartitionTable.Partition other : partitions) {
                if (other.offset == partition.offset && other.length == partition.length) found = true;
                if (other.offset > partition.offset) end = Math.min(end, other.offset);
            }
            if (!found) throw new IOException("分区表已变化，请刷新后重试。");
            if (!"NTFS".equals(partition.filesystem)) throw new IOException("目前仅支持调整 NTFS 分区大小，其他分区仍可浏览和读写。");
            tableEntry(disk, gpt, partition);
            return end - partition.offset;
        } catch (ArithmeticException exception) {
            throw new IOException("分区大小超出支持范围。", exception);
        }
    }

    static void resize(File image, PartitionTable.Partition partition, long bytes,
        Copy copy, Resizer resizer) throws IOException {
        long maximum = maximum(image, partition);
        if (bytes < (16L << 20) || bytes > maximum || bytes % (1 << 20) != 0)
            throw new IOException("容量必须至少为 16 MiB，按 MiB 对齐，且不能超过相邻分区或磁盘末尾。");
        if (bytes == partition.length) throw new IOException("分区容量没有变化。");
        if (backup(image).exists()) throw new IOException("上次调整前的备份仍存在。请先恢复或删除旧备份，再调整分区。");
        long available = Math.max(bytes, partition.length);
        resizer.run(partition.offset, available, bytes, true);
        File temporary = new File(backup(image).getPath() + ".creating");
        Files.deleteIfExists(temporary.toPath());
        try {
            copy.run(image, temporary);
            if (temporary.length() != image.length()) throw new IOException("磁盘备份不完整，系统盘未修改。");
            PartitionTable.read(temporary);
            Files.move(temporary.toPath(), backup(image).toPath(), StandardCopyOption.ATOMIC_MOVE);
        } finally {
            Files.deleteIfExists(temporary.toPath());
        }
        try {
            try (FileOutputStream marker = new FileOutputStream(pending(image))) {
                marker.write("restore-before-opening".getBytes(java.nio.charset.StandardCharsets.US_ASCII));
                marker.getFD().sync();
            }
            if (bytes > partition.length) resizeTable(image, partition, bytes);
            resizer.run(partition.offset, available, bytes, false);
            if (bytes < partition.length) resizeTable(image, partition, bytes);
            writeNtfsBackup(image, partition.offset, bytes);
            PartitionTable.read(image);
            Files.delete(pending(image).toPath());
        } catch (IOException | RuntimeException failure) {
            try { restore(image); }
            catch (IOException rollback) { failure.addSuppressed(rollback); }
            throw failure;
        }
    }

    static void resizeTable(File image, PartitionTable.Partition partition, long bytes) throws IOException {
        try (RandomAccessFile disk = new RandomAccessFile(image, "rw")) {
            Gpt gpt = gpt(disk);
            int entry = tableEntry(disk, gpt, partition);
            if (gpt != null) {
                if (bytes % gpt.sector != 0) throw new IOException("分区容量未按扇区对齐。");
                put64(gpt.table, entry + 40, (partition.offset + bytes) / gpt.sector - 1);
                writeGpt(disk, gpt);
            } else {
                if (bytes % 512 != 0 || bytes / 512 > 0xffffffffL) throw new IOException("MBR 分区大小超出支持范围。");
                byte[] mbr = read(disk, 0, 512);
                put32(mbr, entry + 12, bytes / 512);
                disk.seek(0);
                disk.write(mbr);
            }
            disk.getFD().sync();
        }
    }

    private static int tableEntry(RandomAccessFile disk, Gpt gpt, PartitionTable.Partition partition) throws IOException {
        if (gpt != null) {
            int entrySize = (int)get32(gpt.header, 84);
            for (int entry = 0; entry < gpt.table.length; entry += entrySize)
                if (get64(gpt.table, entry + 32) * gpt.sector == partition.offset &&
                    (get64(gpt.table, entry + 40) - get64(gpt.table, entry + 32) + 1) * gpt.sector == partition.length)
                    return entry;
        } else {
            byte[] mbr = read(disk, 0, 512);
            for (int entry = 446; entry < 510; entry += 16)
                if ((mbr[entry + 4] & 255) == 7 && get32(mbr, entry + 8) * 512 == partition.offset &&
                    get32(mbr, entry + 12) * 512 == partition.length) return entry;
        }
        throw new IOException("暂不支持调整无分区表的卷或 MBR 逻辑分区；支持 GPT 与 MBR 主分区中的 NTFS。");
    }

    private static void writeNtfsBackup(File image, long offset, long bytes) throws IOException {
        try (RandomAccessFile disk = new RandomAccessFile(image, "rw")) {
            byte[] boot = read(disk, offset, 512);
            int sector = (boot[11] & 255) | (boot[12] & 255) << 8;
            if (sector < 512 || sector > 4096 || (sector & (sector - 1)) != 0)
                throw new IOException("调整后的 NTFS 引导扇区无效。");
            long backupOffset = Math.multiplyExact(get64(boot, 40), sector);
            if (backupOffset < sector || backupOffset > bytes - sector)
                throw new IOException("调整后的 NTFS 卷大小超出分区范围。");
            byte[] bootSector = read(disk, offset, sector);
            disk.seek(offset + backupOffset);
            disk.write(bootSector);
            disk.getFD().sync();
        } catch (ArithmeticException exception) { throw new IOException("NTFS 卷容量无效。", exception); }
    }

    private static final class Gpt {
        final int sector;
        final byte[] header, table;
        Gpt(int sector, byte[] header, byte[] table) {
            this.sector = sector; this.header = header; this.table = table;
        }
    }

    private static Gpt gpt(RandomAccessFile disk) throws IOException {
        for (int sector : new int[]{512, 4096}) {
            if (disk.length() < sector * 2L) continue;
            byte[] header = read(disk, sector, sector);
            if (!new String(header, 0, 8, java.nio.charset.StandardCharsets.US_ASCII).equals("EFI PART")) continue;
            long bytes = get32(header, 80) * get32(header, 84);
            if (bytes <= 0 || bytes > 16L << 20) throw new IOException("GPT 分区表大小无效。");
            byte[] table = read(disk, Math.multiplyExact(get64(header, 72), sector), (int)bytes);
            byte[] secondary = read(disk, Math.multiplyExact(get64(header, 32), sector), sector);
            byte[] checked = secondary.clone();
            long checksum = get32(checked, 16);
            put32(checked, 16, 0);
            int headerSize = (int)get32(checked, 12);
            if (headerSize < 92 || headerSize > sector || crc(checked, headerSize) != checksum ||
                get64(secondary, 24) != get64(header, 32) || get64(secondary, 32) != 1 ||
                get32(secondary, 88) != get32(header, 88))
                throw new IOException("备份 GPT 表无效，请先修复分区表。");
            byte[] secondaryTable = read(disk, Math.multiplyExact(get64(secondary, 72), sector), (int)bytes);
            if (crc(secondaryTable, secondaryTable.length) != get32(header, 88))
                throw new IOException("备份 GPT 分区列表校验失败。");
            return new Gpt(sector, header, table);
        }
        return null;
    }

    private static void writeGpt(RandomAccessFile disk, Gpt gpt) throws IOException {
        byte[] secondary = gpt.header.clone();
        long last = get64(gpt.header, 32);
        long tableSectors = (gpt.table.length + gpt.sector - 1L) / gpt.sector;
        put64(secondary, 24, last);
        put64(secondary, 32, 1);
        put64(secondary, 72, last - tableSectors);
        put32(gpt.header, 88, crc(gpt.table, gpt.table.length));
        put32(secondary, 88, get32(gpt.header, 88));
        checksum(gpt.header);
        checksum(secondary);
        disk.seek((last - tableSectors) * gpt.sector);
        disk.write(gpt.table);
        disk.seek(last * gpt.sector);
        disk.write(secondary);
        disk.getFD().sync();
        disk.seek(get64(gpt.header, 72) * gpt.sector);
        disk.write(gpt.table);
        disk.seek(gpt.sector);
        disk.write(gpt.header);
        disk.getFD().sync();
    }

    private static void checksum(byte[] header) {
        put32(header, 16, 0);
        put32(header, 16, crc(header, (int)get32(header, 12)));
    }
    private static long crc(byte[] bytes, int length) {
        CRC32 crc = new CRC32();
        crc.update(bytes, 0, length);
        return crc.getValue();
    }
    private static byte[] read(RandomAccessFile disk, long offset, int length) throws IOException {
        if (offset < 0 || offset > disk.length() || length > disk.length() - offset) throw new IOException("磁盘元数据不完整。");
        byte[] bytes = new byte[length];
        disk.seek(offset);
        disk.readFully(bytes);
        return bytes;
    }
    private static long get32(byte[] bytes, int offset) {
        return ByteBuffer.wrap(bytes, offset, 4).order(ByteOrder.LITTLE_ENDIAN).getInt() & 0xffffffffL;
    }
    private static long get64(byte[] bytes, int offset) {
        return ByteBuffer.wrap(bytes, offset, 8).order(ByteOrder.LITTLE_ENDIAN).getLong();
    }
    private static void put32(byte[] bytes, int offset, long value) {
        ByteBuffer.wrap(bytes, offset, 4).order(ByteOrder.LITTLE_ENDIAN).putInt((int)value);
    }
    private static void put64(byte[] bytes, int offset, long value) {
        ByteBuffer.wrap(bytes, offset, 8).order(ByteOrder.LITTLE_ENDIAN).putLong(value);
    }
}
