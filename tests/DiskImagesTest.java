package org.windowsios.android;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.OutputStream;
import java.util.Arrays;
import java.io.RandomAccessFile;
import java.nio.file.Files;
import java.nio.file.Path;

public final class DiskImagesTest {
    public static void main(String[] arguments) throws Exception {
        assert DiskImages.bytesForGiB("64") == (64L << 30);
        assert DiskImages.bytesForGiB(" 37 ") == (37L << 30);
        assert DiskImages.bytesForGiB("256") == (256L << 30);
        for (String text : new String[]{"", "0", "-1", "1.5", "abc", "8589934592", "999999999999999999999"}) {
            try {
                DiskImages.bytesForGiB(text);
                throw new AssertionError("Invalid capacity accepted: " + text);
            } catch (IllegalArgumentException expected) {
                assert !expected.getMessage().isEmpty();
            }
        }
        Path directory = Files.createTempDirectory("disk-images-test-");
        Path image = directory.resolve("windows.img");
        try {
            DiskImages.createBlank(image.toFile(), 1L << 20);
            assert Files.size(image) == (1L << 20);
            try (RandomAccessFile disk = new RandomAccessFile(image.toFile(), "rw")) {
                assert disk.read() == 0;
                disk.seek((1L << 20) - 1);
                assert disk.read() == 0;
                disk.seek(0);
                disk.write(42);
            }
            try {
                DiskImages.createBlank(image.toFile(), 2L << 20);
                throw new AssertionError("Existing disk replaced");
            } catch (IOException expected) {
                assert Files.size(image) == (1L << 20);
                try (RandomAccessFile disk = new RandomAccessFile(image.toFile(), "r")) {
                    assert disk.read() == 42;
                }
            }
            for (long size : new long[]{-512, 0, 513}) {
                try {
                    DiskImages.createBlank(directory.resolve("invalid.img").toFile(), size);
                    throw new AssertionError("Invalid size accepted");
                } catch (IOException expected) {
                    assert !Files.exists(directory.resolve("invalid.img"));
                }
            }
            testExport(directory);
            try (java.util.stream.Stream<Path> files = Files.list(directory)) {
                assert files.count() == 1 : "Temporary image leaked";
            }
        } finally {
            Files.deleteIfExists(image);
            Files.delete(directory);
        }
        System.out.println("PASS: disk creation, overwrite protection, streaming export, progress, cancellation and failure handling");
    }

    private static void expectExportFailure(File source, OutputStream output, DiskImages.Progress progress) throws Exception {
        try {
            DiskImages.export(source, output, progress);
            throw new AssertionError("Invalid export succeeded");
        } catch (IOException expected) {
            assert !expected.getMessage().isEmpty();
        }
    }

    private static void testExport(Path directory) throws Exception {
        Path source = directory.resolve("export.img");
        byte[] expected = new byte[(2 << 20) + 512];
        for (int index = 0; index < expected.length; index++) expected[index] = (byte)(index * 31 + index / 512);
        try {
            Files.write(source, expected);
            ByteArrayOutputStream output = new ByteArrayOutputStream();
            long[] previous = {-1};
            int[] updates = {0};
            long copied = DiskImages.export(source.toFile(), output, (bytes, total) -> {
                assert total == expected.length;
                assert bytes >= 0 && bytes <= total && bytes > previous[0];
                previous[0] = bytes;
                updates[0]++;
            });
            assert copied == expected.length && previous[0] == expected.length;
            assert updates[0] == 4;
            assert Arrays.equals(output.toByteArray(), expected);
            assert Arrays.equals(Files.readAllBytes(source), expected) : "Export changed original";

            ByteArrayOutputStream cancelled = new ByteArrayOutputStream();
            expectExportFailure(source.toFile(), cancelled, (bytes, total) -> {
                if (bytes >= (1 << 20)) throw new IOException("Cancelled");
            });
            assert cancelled.size() == (1 << 20);
            expectExportFailure(source.toFile(), new OutputStream() {
                @Override public void write(int value) throws IOException { throw new IOException("Destination full"); }
            }, (bytes, total) -> {});
            expectExportFailure(source.toFile(), new ByteArrayOutputStream() {
                @Override public void flush() throws IOException { throw new IOException("Flush failed"); }
            }, (bytes, total) -> {});
            Thread.currentThread().interrupt();
            try {
                expectExportFailure(source.toFile(), new ByteArrayOutputStream(), (bytes, total) -> {});
                assert Thread.currentThread().isInterrupted();
            } finally { Thread.interrupted(); }
            assert Arrays.equals(Files.readAllBytes(source), expected) : "Failed export changed original";

            expectExportFailure(directory.resolve("missing.img").toFile(), new ByteArrayOutputStream(), (bytes, total) -> {});
            expectExportFailure(directory.toFile(), new ByteArrayOutputStream(), (bytes, total) -> {});
            Files.write(source, new byte[0]);
            expectExportFailure(source.toFile(), new ByteArrayOutputStream(), (bytes, total) -> {});

            for (long length : new long[]{512, expected.length + 512}) {
                Files.write(source, expected);
                expectExportFailure(source.toFile(), new ByteArrayOutputStream(), (bytes, total) -> {
                    if (bytes == (1 << 20)) {
                        try (RandomAccessFile disk = new RandomAccessFile(source.toFile(), "rw")) {
                            disk.setLength(length);
                        }
                    }
                });
            }
            try (RandomAccessFile disk = new RandomAccessFile(source.toFile(), "rw")) {
                disk.setLength((4L << 30) + 512);
            }
            expectExportFailure(source.toFile(), new ByteArrayOutputStream(), (bytes, total) -> {
                assert total == (4L << 30) + 512 : "Large image size truncated";
                if (bytes >= (1 << 20)) throw new IOException("Large export cancelled");
            });
        } finally { Files.deleteIfExists(source); }
    }
}
