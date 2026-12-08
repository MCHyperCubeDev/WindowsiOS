package org.windowsios.android;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.file.Files;
import java.nio.file.Path;

final class DiskImages {
    interface Progress {
        void update(long copied, long total) throws IOException;
    }

    static long export(File source, OutputStream output, Progress progress) throws IOException {
        if (!source.isFile() || source.length() == 0)
            throw new IOException("待导出的文件不存在或为空。");
        long total = source.length();
        long modified = source.lastModified();
        long copied = 0;
        progress.update(0, total);
        try (InputStream input = Files.newInputStream(source.toPath())) {
            byte[] buffer = new byte[1 << 20];
            while (copied < total) {
                if (Thread.currentThread().isInterrupted()) throw new IOException("导出已中断。");
                int count = input.read(buffer, 0, (int)Math.min(buffer.length, total - copied));
                if (count < 0) throw new IOException("源文件读取不完整，请重新导出。");
                output.write(buffer, 0, count);
                copied += count;
                progress.update(copied, total);
            }
            if (input.read() != -1 || source.length() != total || source.lastModified() != modified)
                throw new IOException("源文件在导出期间发生变化，请关闭虚拟机后重新导出。");
        }
        output.flush();
        return copied;
    }

    static long bytesForGiB(String text) {
        try {
            long gib = Long.parseLong(text.trim());
            if (gib <= 0) throw new IllegalArgumentException("请输入大于 0 的整数容量。");
            return Math.multiplyExact(gib, 1L << 30);
        } catch (NumberFormatException | ArithmeticException exception) {
            throw new IllegalArgumentException("请输入有效的整数容量，数值不能过大。");
        }
    }

    static void createBlank(File target, long bytes) throws IOException {
        if (bytes < 512 || bytes % 512 != 0)
            throw new IOException("磁盘容量必须为正数，且为 512 字节的整数倍。");
        if (target.exists()) throw new IOException("系统盘已存在，已取消创建，不会覆盖已有数据。");
        Path temporary = Files.createTempFile(target.getParentFile().toPath(), "windows-", ".creating");
        try {
            try (RandomAccessFile disk = new RandomAccessFile(temporary.toFile(), "rw")) {
                disk.setLength(bytes);
                disk.getFD().sync();
            }
            Files.move(temporary, target.toPath());
        } finally {
            Files.deleteIfExists(temporary);
        }
    }
}
