package org.windowsios.android;

import java.io.ByteArrayInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.util.Arrays;

public final class DriverMediaTest {
    public static void main(String[] arguments) throws Exception {
        File directory = Files.createTempDirectory("driver-media-test").toFile();
        File image = new File(directory, "virtio_win.iso");
        try {
            try (FileInputStream source = new FileInputStream(arguments[0])) {
                assert DriverMedia.prepare(source, directory).equals(image);
            }
            byte[] verified = Files.readAllBytes(image.toPath());
            assert verified.length == DriverMedia.SIZE;
            int descriptor = 16 * 2048;
            assert verified[descriptor] == 1;
            assert verified[descriptor + 1] == 'C';
            assert verified[descriptor + 2] == 'D';
            assert verified[descriptor + 3] == '0';
            assert verified[descriptor + 4] == '0';
            assert verified[descriptor + 5] == '1';
            assert verified[descriptor + 6] == 1;
            for (byte[] invalid : new byte[][] {new byte[16], new byte[(int)DriverMedia.SIZE]}) {
                try {
                    DriverMedia.prepare(new ByteArrayInputStream(invalid), directory);
                    throw new AssertionError("Invalid ISO accepted");
                } catch (IOException expected) {
                    assert Arrays.equals(verified, Files.readAllBytes(image.toPath()));
                    assert directory.list().length == 1;
                }
            }
            try (FileInputStream source = new FileInputStream(arguments[0])) {
                assert DriverMedia.prepare(source, directory).equals(image);
            }
            System.out.println("PASS: ARM64 ISO checksum, replacement, corruption and partial-copy cleanup");
        } finally {
            image.delete();
            directory.delete();
        }
    }
}
