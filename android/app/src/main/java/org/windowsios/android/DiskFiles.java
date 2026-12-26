package org.windowsios.android;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;

final class DiskFiles implements AutoCloseable {
    static { System.loadLibrary("windowsdisk"); }

    interface Progress {
        boolean update(long bytes);
    }

    static final class Entry {
        final String name;
        final boolean directory;
        final long size;

        Entry(byte[] name, boolean directory, long size) {
            this.name = new String(name, StandardCharsets.UTF_8);
            this.directory = directory;
            this.size = size;
        }
    }

    static final class Lock implements AutoCloseable {
        private int descriptor;
        Lock(File image) throws IOException { descriptor = acquireLock(image.getAbsolutePath()); }
        @Override public void close() {
            if (descriptor >= 0) releaseLock(descriptor);
            descriptor = -1;
        }
        int descriptor() { return descriptor; }
    }

    private long handle;

    DiskFiles(File image, File pauseFile) throws IOException {
        handle = open(image.getAbsolutePath(), pauseFile == null ? null : pauseFile.getAbsolutePath());
    }

    void select(PartitionTable.Partition partition) throws IOException {
        select(handle, partition.offset, partition.length);
    }

    ArrayList<Entry> list(String path) throws IOException {
        ArrayList<Entry> entries = list(handle, bytes(path));
        entries.sort((first, second) -> {
            if (first.directory != second.directory) return first.directory ? -1 : 1;
            return first.name.compareToIgnoreCase(second.name);
        });
        return entries;
    }

    void exportFile(String path, int descriptor, Progress progress) throws IOException {
        transfer(handle, bytes(path), descriptor, false, progress);
    }

    void importFile(String path, int descriptor, Progress progress) throws IOException {
        transfer(handle, bytes(path), descriptor, true, progress);
    }

    void mkdir(String path) throws IOException { change(handle, bytes(path), null, 0); }
    void delete(String path) throws IOException { change(handle, bytes(path), null, 1); }
    void rename(String path, String destination) throws IOException {
        change(handle, bytes(path), bytes(destination), 2);
    }

    private static byte[] bytes(String path) { return path.getBytes(StandardCharsets.UTF_8); }

    @Override public void close() throws IOException {
        long previous = handle;
        handle = 0;
        if (previous != 0) close(previous);
    }

    private static native long open(String image, String pauseFile) throws IOException;
    private static native void select(long handle, long offset, long length) throws IOException;
    private static native ArrayList<Entry> list(long handle, byte[] path) throws IOException;
    private static native void transfer(long handle, byte[] path, int descriptor, boolean importing, Progress progress) throws IOException;
    private static native void change(long handle, byte[] path, byte[] destination, int operation) throws IOException;
    private static native void close(long handle) throws IOException;
    private static native int acquireLock(String image) throws IOException;
    private static native void releaseLock(int descriptor);
    static native void copyImage(String source, String destination, Progress progress) throws IOException;
    static native void syncDirectory(String path) throws IOException;
    static native int runResizeTool(String executable, String image, long offset, long length,
        long target, boolean check, int lock, String log) throws IOException;
}
