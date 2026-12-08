package org.windowsios.android;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.zip.CRC32;

final class PartitionTable {
    static final class Partition {
        final String name;
        final String type;
        final String filesystem;
        final long offset;
        final long length;

        Partition(String name, String type, String filesystem, long offset, long length) {
            this.name = name;
            this.type = type;
            this.filesystem = filesystem;
            this.offset = offset;
            this.length = length;
        }
    }

    static ArrayList<Partition> read(File image) throws IOException {
        try (RandomAccessFile disk = new RandomAccessFile(image, "r")) {
            ArrayList<Partition> partitions = new ArrayList<>();
            if (disk.length() < 512) throw new IOException("系统盘太小，无法读取分区表。");
            byte[] boot = read(disk, 0, 512);
            for (int sector : new int[]{512, 4096}) {
                if (disk.length() >= sector + 512 && ascii(read(disk, sector, 8), 0, "EFI PART")) {
                    readGpt(disk, sector, partitions);
                    checkOverlap(partitions);
                    return partitions;
                }
            }
            String filesystem = filesystem(boot);
            if (!filesystem.isEmpty()) {
                partitions.add(new Partition("整个磁盘", "无分区表", filesystem, 0, disk.length()));
                return partitions;
            }
            if ((boot[510] & 255) != 0x55 || (boot[511] & 255) != 0xaa) return partitions;
            HashSet<Long> visited = new HashSet<>();
            for (int index = 0; index < 4; index++) {
                int entry = 446 + 16 * index;
                int type = boot[entry + 4] & 255;
                long start = u32(boot, entry + 8), sectors = u32(boot, entry + 12);
                if (type == 0 || sectors == 0) continue;
                if (type == 0xee) throw new IOException("发现 GPT 保护分区，但 GPT 表无效，已停止读取。");
                if (extended(type)) {
                    readExtended(disk, start, sectors, partitions, visited);
                } else {
                    add(disk, partitions, "主分区 " + (index + 1), mbrType(type), start * 512, sectors * 512);
                }
            }
            checkOverlap(partitions);
            return partitions;
        } catch (ArithmeticException exception) {
            throw new IOException("分区表中的容量或偏移无效。", exception);
        }
    }

    private static void readGpt(RandomAccessFile disk, int sector, ArrayList<Partition> partitions) throws IOException {
        byte[] header = read(disk, sector, sector);
        long headerSize = u32(header, 12);
        if (headerSize < 92 || headerSize > sector || u64(header, 24) != 1)
            throw new IOException("GPT 分区表头无效。");
        long expected = u32(header, 16);
        for (int index = 16; index < 20; index++) header[index] = 0;
        CRC32 crc = new CRC32();
        crc.update(header, 0, (int)headerSize);
        if (crc.getValue() != expected) throw new IOException("GPT 表头校验失败，请先修复或备份磁盘。");
        long tableLba = u64(header, 72);
        long count = u32(header, 80), entrySize = u32(header, 84);
        if (count == 0 || count > 16384 || entrySize < 128 || entrySize > 4096 ||
            (entrySize & 7) != 0 || count * entrySize > 16L << 20)
            throw new IOException("GPT 分区表大小无效。");
        byte[] entries = read(disk, Math.multiplyExact(tableLba, sector), (int)(count * entrySize));
        crc.reset();
        crc.update(entries);
        if (crc.getValue() != u32(header, 88)) throw new IOException("GPT 分区列表校验失败。");
        long firstUsable = u64(header, 40), lastUsable = u64(header, 48);
        for (int index = 0; index < count; index++) {
            int entry = (int)(index * entrySize);
            boolean empty = true;
            for (int offset = 0; offset < 16; offset++) empty &= entries[entry + offset] == 0;
            if (empty) continue;
            long start = u64(entries, entry + 32), end = u64(entries, entry + 40);
            if (start < firstUsable || end < start || end > lastUsable)
                throw new IOException("GPT 分区超出可用范围。");
            String name = new String(entries, entry + 56, 72, StandardCharsets.UTF_16LE);
            int terminator = name.indexOf('\0');
            if (terminator >= 0) name = name.substring(0, terminator);
            if (name.isEmpty()) name = "分区 " + (index + 1);
            String type;
            switch ((int)u32(entries, entry)) {
                case 0xc12a7328: type = "EFI 系统分区"; break;
                case 0xe3c9e316: type = "Microsoft 保留分区"; break;
                case 0xebd0a0a2: type = "基本数据分区"; break;
                case 0xde94bba4: type = "Windows 恢复分区"; break;
                default: type = "GPT 分区"; break;
            }
            add(disk, partitions, (index + 1) + " · " + name, type,
                Math.multiplyExact(start, sector), Math.multiplyExact(Math.addExact(end - start, 1), sector));
        }
    }

    private static void readExtended(RandomAccessFile disk, long base, long sectors,
        ArrayList<Partition> partitions, HashSet<Long> visited) throws IOException {
        long next = base, limit = base + sectors;
        for (int index = 0; index < 128; index++) {
            if (next < base || next >= limit || !visited.add(next))
                throw new IOException("扩展分区链无效或存在循环。");
            byte[] ebr = read(disk, next * 512, 512);
            if ((ebr[510] & 255) != 0x55 || (ebr[511] & 255) != 0xaa)
                throw new IOException("扩展分区签名无效。");
            int type = ebr[450] & 255;
            long start = next + u32(ebr, 454), size = u32(ebr, 458);
            if (type != 0 && size != 0) {
                if (start < base || start + size > limit) throw new IOException("逻辑分区超出扩展分区范围。");
                add(disk, partitions, "逻辑分区 " + (index + 1), mbrType(type), start * 512, size * 512);
            }
            int followingType = ebr[466] & 255;
            if (followingType == 0) return;
            if (!extended(followingType)) throw new IOException("扩展分区链类型无效。");
            next = base + u32(ebr, 470);
        }
        throw new IOException("扩展分区数量过多。");
    }

    private static void add(RandomAccessFile disk, ArrayList<Partition> partitions, String name,
        String type, long offset, long length) throws IOException {
        if (offset < 0 || length < 512 || offset > disk.length() || length > disk.length() - offset)
            throw new IOException("分区超出磁盘镜像范围。");
        partitions.add(new Partition(name, type, filesystem(read(disk, offset, 512)), offset, length));
    }

    private static void checkOverlap(ArrayList<Partition> partitions) throws IOException {
        ArrayList<Partition> sorted = new ArrayList<>(partitions);
        sorted.sort((first, second) -> Long.compare(first.offset, second.offset));
        long end = 0;
        for (Partition partition : sorted) {
            if (partition.offset < end) throw new IOException("分区范围重叠，已停止读取。");
            end = partition.offset + partition.length;
        }
    }

    private static boolean extended(int type) { return type == 5 || type == 15 || type == 0x85; }
    private static String mbrType(int type) { return String.format(java.util.Locale.ROOT, "MBR · 0x%02X", type); }

    private static String filesystem(byte[] boot) {
        if (ascii(boot, 3, "NTFS    ")) return "NTFS";
        if (ascii(boot, 3, "-FVE-FS-")) return "BitLocker";
        if (ascii(boot, 3, "EXFAT   ")) return "exFAT";
        if (ascii(boot, 54, "FAT12   ")) return "FAT12";
        if (ascii(boot, 54, "FAT16   ")) return "FAT16";
        if (ascii(boot, 82, "FAT32   ")) return "FAT32";
        int sector = (boot[11] & 255) | (boot[12] & 255) << 8;
        if ((boot[510] & 255) == 0x55 && (boot[511] & 255) == 0xaa &&
            (sector == 512 || sector == 1024 || sector == 2048 || sector == 4096) &&
            boot[13] != 0 && boot[16] != 0 && boot[16] <= 2) return "FAT";
        return "";
    }

    private static boolean ascii(byte[] bytes, int offset, String text) {
        for (int index = 0; index < text.length(); index++)
            if (bytes[offset + index] != (byte)text.charAt(index)) return false;
        return true;
    }

    private static byte[] read(RandomAccessFile disk, long offset, int length) throws IOException {
        if (offset < 0 || offset > disk.length() || length > disk.length() - offset)
            throw new IOException("分区表或文件系统数据不完整。");
        byte[] bytes = new byte[length];
        disk.seek(offset);
        disk.readFully(bytes);
        return bytes;
    }

    private static long u32(byte[] bytes, int offset) {
        return ByteBuffer.wrap(bytes, offset, 4).order(ByteOrder.LITTLE_ENDIAN).getInt() & 0xffffffffL;
    }

    private static long u64(byte[] bytes, int offset) throws IOException {
        long value = ByteBuffer.wrap(bytes, offset, 8).order(ByteOrder.LITTLE_ENDIAN).getLong();
        if (value < 0) throw new IOException("分区偏移超出支持范围。");
        return value;
    }
}
