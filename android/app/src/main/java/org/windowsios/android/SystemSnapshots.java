package org.windowsios.android;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Properties;
import java.util.UUID;

final class SystemSnapshots {
    static final String[] FILES = {"windows.img", "code.fd", "vars.fd"};

    interface Storage {
        void copy(File source, File destination) throws IOException;
        void sync(File directory) throws IOException;
        void progress(String operation, long bytes) throws IOException;
    }

    static final class Entry {
        final File folder;
        final String name;
        final long created, bytes;

        Entry(File folder, Properties metadata) throws IOException {
            this.folder = folder;
            name = metadata.getProperty("name", "");
            created = number(metadata, "created");
            long total = 0;
            for (String filename : FILES) {
                long size = number(metadata, filename + ".size");
                if (size < -1 || size > Long.MAX_VALUE - total)
                    throw new IOException("快照容量记录无效。");
                if (size >= 0) total += size;
            }
            bytes = total;
        }
    }

    private final File directory, snapshots;
    private final Storage storage;

    SystemSnapshots(File directory, Storage storage) {
        this.directory = directory;
        this.snapshots = new File(directory, "snapshots");
        this.storage = storage;
    }

    static File pending(File directory) { return new File(directory, "windows.img.snapshot-restore"); }

    static void requireReady(File directory) throws IOException {
        if (pending(directory).exists())
            throw new IOException("上次快照恢复被中断，请先打开“系统快照”完成恢复保护。");
        if (DiskResize.pending(new File(directory, "windows.img")).exists())
            throw new IOException("上次分区调整被中断，请先打开“浏览硬盘”恢复备份。");
    }

    ArrayList<Entry> list() throws IOException {
        ArrayList<Entry> entries = new ArrayList<>();
        if (!snapshots.exists()) return entries;
        for (File folder : children(snapshots)) {
            if (!folder.getName().matches("[0-9a-f-]{36}")) continue;
            owned(folder);
            entries.add(new Entry(folder, metadata(folder)));
        }
        entries.sort((first, second) -> Long.compare(second.created, first.created));
        return entries;
    }

    Entry create(String name) throws IOException {
        requireReady(directory);
        if (name == null || name.trim().isEmpty() || name.trim().length() > 100)
            throw new IOException("快照名称需要 1–100 个字符。");
        mkdir(snapshots);
        File temporary = new File(snapshots, ".creating-" + UUID.randomUUID());
        mkdir(temporary);
        try {
            Properties metadata = new Properties();
            metadata.setProperty("format", "1");
            metadata.setProperty("name", name.trim());
            metadata.setProperty("created", Long.toString(System.currentTimeMillis()));
            for (String filename : FILES) {
                File source = new File(directory, filename);
                if (Files.isSymbolicLink(source.toPath())) throw new IOException("不支持符号链接：" + filename);
                if (!source.exists() && filename.equals("vars.fd")) {
                    metadata.setProperty(filename + ".size", "-1");
                    continue;
                }
                if (!source.isFile() || source.length() == 0)
                    throw new IOException("请先准备系统盘和固件：" + filename);
                File destination = new File(temporary, filename);
                storage.progress("正在保存 " + filename, 0);
                storage.copy(source, destination);
                if (destination.length() != source.length()) throw new IOException("快照复制不完整：" + filename);
                metadata.setProperty(filename + ".size", Long.toString(destination.length()));
                metadata.setProperty(filename + ".sha256", digest(destination));
            }
            write(new File(temporary, "snapshot.properties"), metadata);
            storage.sync(temporary);
            File complete = new File(snapshots, UUID.randomUUID().toString());
            move(temporary, complete);
            storage.sync(snapshots);
            return new Entry(complete, metadata);
        } finally {
            if (temporary.exists()) removeTree(temporary);
        }
    }

    void restore(Entry entry) throws IOException {
        requireReady(directory);
        owned(entry.folder);
        Properties metadata = metadata(entry.folder);
        File transaction = pending(directory);
        mkdir(transaction);
        try {
            File staged = new File(transaction, "new");
            File previous = new File(transaction, "old");
            mkdir(staged);
            mkdir(previous);
            Properties journal = new Properties();
            for (String filename : FILES) {
                File current = new File(directory, filename);
                if (Files.isSymbolicLink(current.toPath()) || (current.exists() && !current.isFile()))
                    throw new IOException("系统文件类型无效：" + filename);
                journal.setProperty(filename, Boolean.toString(current.exists()));
                long size = number(metadata, filename + ".size");
                if (size == -1 && filename.equals("vars.fd")) continue;
                File source = new File(entry.folder, filename);
                verify(source, metadata);
                File destination = new File(staged, filename);
                storage.progress("正在准备恢复 " + filename, 0);
                storage.copy(source, destination);
                verify(destination, metadata);
            }
            storage.sync(staged);
            storage.sync(previous);
            write(new File(transaction, "journal.tmp"), journal);
            move(new File(transaction, "journal.tmp"), new File(transaction, "ready.properties"));
            storage.sync(transaction);
            storage.sync(directory);
            for (String filename : FILES) {
                File current = new File(directory, filename);
                if (current.exists()) {
                    move(current, new File(previous, filename));
                    storage.sync(previous);
                    storage.sync(directory);
                }
                File replacement = new File(staged, filename);
                if (replacement.exists()) {
                    move(replacement, current);
                    storage.sync(staged);
                    storage.sync(directory);
                }
            }
            finish(transaction);
        } catch (IOException | RuntimeException failure) {
            try { recover(); }
            catch (IOException rollback) { failure.addSuppressed(rollback); }
            throw failure;
        }
    }

    void recover() throws IOException {
        File transaction = pending(directory);
        if (transaction.exists()) {
            if (Files.isSymbolicLink(transaction.toPath())) throw new IOException("快照恢复目录无效。");
            File journalFile = new File(transaction, "ready.properties");
            if (journalFile.exists() && !new File(transaction, "finished").exists()) {
                Properties journal = read(journalFile);
                for (String filename : FILES) {
                    String present = journal.getProperty(filename);
                    if (!"true".equals(present) && !"false".equals(present))
                        throw new IOException("快照恢复记录损坏，请保留目录，不要启动虚拟机。");
                }
                File previous = new File(transaction, "old");
                for (String filename : FILES) {
                    File backup = new File(previous, filename);
                    File current = new File(directory, filename);
                    if (backup.exists()) {
                        move(backup, current);
                        storage.sync(previous);
                    } else if ("false".equals(journal.getProperty(filename))) {
                        Files.deleteIfExists(current.toPath());
                    }
                    storage.sync(directory);
                }
            }
            finish(transaction);
        }
        for (File child : children(directory))
            if (child.getName().startsWith(".snapshot-cleanup-")) removeTree(child);
        if (snapshots.exists())
            for (File child : children(snapshots))
                if (child.getName().startsWith(".creating-")) removeTree(child);
    }

    void delete(Entry entry) throws IOException {
        requireReady(directory);
        owned(entry.folder);
        File trash = new File(directory, ".snapshot-cleanup-" + UUID.randomUUID());
        move(entry.folder, trash);
        storage.sync(snapshots);
        storage.sync(directory);
        removeTree(trash);
    }

    private void finish(File transaction) throws IOException {
        File marker = new File(transaction, "finished");
        if (!marker.exists()) write(marker, new Properties());
        storage.sync(transaction);
        File trash = new File(directory, ".snapshot-cleanup-" + UUID.randomUUID());
        move(transaction, trash);
        storage.sync(directory);
        removeTree(trash);
    }

    private void owned(File folder) throws IOException {
        if (!folder.getName().matches("[0-9a-f-]{36}") || Files.isSymbolicLink(folder.toPath()) ||
            !folder.getCanonicalFile().getParentFile().equals(snapshots.getCanonicalFile()))
            throw new IOException("快照路径无效。");
    }

    private Properties metadata(File folder) throws IOException {
        Properties metadata = read(new File(folder, "snapshot.properties"));
        if (!"1".equals(metadata.getProperty("format"))) throw new IOException("快照版本不受支持。");
        new Entry(folder, metadata);
        return metadata;
    }

    private void verify(File file, Properties metadata) throws IOException {
        if (!file.isFile() || Files.isSymbolicLink(file.toPath()) ||
            file.length() != number(metadata, file.getName() + ".size") ||
            !digest(file).equals(metadata.getProperty(file.getName() + ".sha256")))
            throw new IOException("快照文件校验失败，系统文件未被替换：" + file.getName());
    }

    private String digest(File file) throws IOException {
        try {
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            try (FileInputStream input = new FileInputStream(file)) {
                byte[] buffer = new byte[1 << 20];
                long done = 0;
                int count;
                storage.progress("正在校验 " + file.getName(), 0);
                while ((count = input.read(buffer)) != -1) {
                    digest.update(buffer, 0, count);
                    done += count;
                    storage.progress("正在校验 " + file.getName(), done);
                }
            }
            StringBuilder text = new StringBuilder();
            for (byte value : digest.digest()) text.append(String.format(java.util.Locale.ROOT, "%02x", value & 255));
            return text.toString();
        } catch (NoSuchAlgorithmException exception) { throw new IOException(exception); }
    }

    private static long number(Properties metadata, String key) throws IOException {
        try { return Long.parseLong(metadata.getProperty(key, "")); }
        catch (NumberFormatException exception) { throw new IOException("快照记录损坏：" + key, exception); }
    }

    private static Properties read(File file) throws IOException {
        if (Files.isSymbolicLink(file.toPath()) || file.length() > (64 << 10))
            throw new IOException("快照记录文件无效。");
        Properties metadata = new Properties();
        try (FileInputStream input = new FileInputStream(file)) { metadata.load(input); }
        return metadata;
    }

    private static void write(File file, Properties metadata) throws IOException {
        try (FileOutputStream output = new FileOutputStream(file)) {
            metadata.store(output, null);
            output.getFD().sync();
        }
    }

    private static void move(File source, File destination) throws IOException {
        for (int attempt = 0; ; attempt++) {
            try {
                Files.move(source.toPath(), destination.toPath(),
                    StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
                return;
            } catch (java.nio.file.AccessDeniedException busy) {
                // Windows directory scanners can briefly hold a rename-blocking handle.
                // Keep the atomic operation and propagate persistent denials unchanged.
                if (File.separatorChar != '\\' || attempt == 9) throw busy;
                try { Thread.sleep(20); }
                catch (InterruptedException interrupted) {
                    Thread.currentThread().interrupt();
                    throw new IOException("快照移动已中断。", interrupted);
                }
            }
        }
    }

    private static void mkdir(File folder) throws IOException {
        if (Files.isSymbolicLink(folder.toPath()) || (!folder.isDirectory() && !folder.mkdirs()))
            throw new IOException("无法创建快照目录：" + folder.getName());
    }

    private static File[] children(File folder) throws IOException {
        File[] children = folder.listFiles();
        if (children == null) throw new IOException("无法读取快照目录。");
        return children;
    }

    private static void removeTree(File file) throws IOException {
        if (Files.isDirectory(file.toPath(), LinkOption.NOFOLLOW_LINKS))
            for (File child : children(file)) removeTree(child);
        Files.delete(file.toPath());
    }
}
