package org.windowsios.android;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.Comparator;
import java.util.Properties;

public final class SystemSnapshotsTest {
    private static final class Crash extends Error {}
    private static final class Storage implements SystemSnapshots.Storage {
        int crashAt = -1, steps, failCopy = -1, copies;
        @Override public void copy(File source, File destination) throws IOException {
            if (++copies == failCopy) throw new IOException("injected ENOSPC");
            Files.copy(source.toPath(), destination.toPath());
        }
        @Override public void sync(File directory) { if (++steps == crashAt) throw new Crash(); }
        @Override public void progress(String operation, long bytes) {}
    }

    private static void state(Path directory, String value, boolean vars) throws IOException {
        for (String name : SystemSnapshots.FILES) {
            if (!vars && name.equals("vars.fd")) Files.deleteIfExists(directory.resolve(name));
            else Files.write(directory.resolve(name), (value + name).getBytes(java.nio.charset.StandardCharsets.UTF_8));
        }
    }

    private static void check(Path directory, String value, boolean vars) throws IOException {
        for (String name : SystemSnapshots.FILES) {
            if (!vars && name.equals("vars.fd")) assert !Files.exists(directory.resolve(name));
            else assert Arrays.equals(Files.readAllBytes(directory.resolve(name)),
                (value + name).getBytes(java.nio.charset.StandardCharsets.UTF_8)) : name;
        }
    }

    public static void main(String[] args) throws Exception {
        Path root = Files.createTempDirectory("system-snapshots-");
        try {
            for (boolean withVars : new boolean[]{true, false}) {
                Path directory = Files.createDirectory(root.resolve(withVars ? "vars" : "no-vars"));
                Storage storage = new Storage();
                SystemSnapshots snapshots = new SystemSnapshots(directory.toFile(), storage);
                state(directory, "snapshot-", withVars);
                SystemSnapshots.Entry entry = snapshots.create("驱动安装前");
                assert snapshots.list().size() == 1;
                assert snapshots.list().get(0).name.equals("驱动安装前");
                state(directory, "changed-", true);
                snapshots.restore(entry);
                check(directory, "snapshot-", withVars);
                snapshots.restore(entry);
                check(directory, "snapshot-", withVars);

                state(directory, "changed-", true);
                byte[] original = Files.readAllBytes(entry.folder.toPath().resolve("windows.img"));
                Files.write(entry.folder.toPath().resolve("windows.img"), new byte[original.length]);
                try { snapshots.restore(entry); throw new AssertionError("corruption accepted"); }
                catch (IOException expected) { check(directory, "changed-", true); }
                Files.write(entry.folder.toPath().resolve("windows.img"), original);
                storage.failCopy = storage.copies + 2;
                try { snapshots.restore(entry); throw new AssertionError("ENOSPC accepted"); }
                catch (IOException expected) { check(directory, "changed-", true); }
                storage.failCopy = -1;
                assert !SystemSnapshots.pending(directory.toFile()).exists();
                storage.failCopy = storage.copies + 1;
                try { snapshots.create("failed"); throw new AssertionError(); }
                catch (IOException expected) { assert snapshots.list().size() == 1; }
                storage.failCopy = -1;

                // Simulate process death at every durable restore boundary.
                for (int boundary = 1; boundary <= 24; boundary++) {
                    state(directory, "changed-", true);
                    storage.steps = 0;
                    storage.crashAt = boundary;
                    try { snapshots.restore(entry); }
                    catch (Crash expected) {
                        if (SystemSnapshots.pending(directory.toFile()).exists()) {
                            try { SystemSnapshots.requireReady(directory.toFile()); throw new AssertionError(); }
                            catch (IOException blocked) {}
                        }
                    }
                    storage.crashAt = -1;
                    snapshots.recover();
                    byte[] disk = Files.readAllBytes(directory.resolve("windows.img"));
                    if (Arrays.equals(disk, original)) check(directory, "snapshot-", withVars);
                    else check(directory, "changed-", true);
                    assert !SystemSnapshots.pending(directory.toFile()).exists();
                }
                snapshots.delete(entry);
                assert snapshots.list().isEmpty();
            }
            // Recovery itself can be interrupted after moving the old disk back.
            Path directory = Files.createDirectory(root.resolve("rollback"));
            state(directory, "old-", true);
            Storage storage = new Storage();
            SystemSnapshots snapshots = new SystemSnapshots(directory.toFile(), storage);
            Path pending = Files.createDirectories(SystemSnapshots.pending(directory.toFile()).toPath());
            Path backup = Files.createDirectory(pending.resolve("old"));
            Properties journal = new Properties();
            for (String name : SystemSnapshots.FILES) {
                journal.setProperty(name, "true");
                Files.move(directory.resolve(name), backup.resolve(name));
            }
            try (FileOutputStream output = new FileOutputStream(pending.resolve("ready.properties").toFile())) {
                journal.store(output, null);
            }
            state(directory, "new-", true);
            storage.crashAt = 1;
            try { snapshots.recover(); throw new AssertionError(); }
            catch (Crash expected) {}
            storage.crashAt = -1;
            snapshots.recover();
            check(directory, "old-", true);
            System.out.println("PASS: snapshot roundtrip, optional NVRAM, repeated restore, integrity, ENOSPC, interrupted restore and rollback");
        } finally {
            try (java.util.stream.Stream<Path> files = Files.walk(root)) {
                for (Path file : (Iterable<Path>)files.sorted(Comparator.reverseOrder())::iterator) Files.delete(file);
            }
        }
    }
}
