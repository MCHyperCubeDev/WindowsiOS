package org.windowsios.android;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;

final class DriverMedia {
    static final String SHA256 = "db8ddce4c59c1b852cdd3e2ba50081096accf716bf00e5d3dc7a6df085284ef6";
    static final long SIZE = 22095872;

    static File prepare(InputStream source, File directory) throws IOException {
        if (!directory.isDirectory() && !directory.mkdirs())
            throw new IOException("无法创建驱动镜像目录。");
        File temporary = File.createTempFile("virtio-arm64-", ".tmp", directory);
        try {
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            long copied = 0;
            byte[] buffer = new byte[65536];
            try (FileOutputStream output = new FileOutputStream(temporary)) {
                int count;
                while ((count = source.read(buffer)) != -1) {
                    copied += count;
                    if (copied > SIZE) throw new IOException("驱动镜像大小不正确。");
                    digest.update(buffer, 0, count);
                    output.write(buffer, 0, count);
                }
                output.getFD().sync();
            }
            byte[] expected = new byte[32];
            for (int index = 0; index < expected.length; index++)
                expected[index] = (byte)Integer.parseInt(SHA256.substring(index * 2, index * 2 + 2), 16);
            if (copied != SIZE || !Arrays.equals(digest.digest(), expected))
                throw new IOException("ARM64 驱动镜像校验失败，请重新安装应用。");
            File image = new File(directory, "virtio_win.iso");
            Files.move(temporary.toPath(), image.toPath(),
                StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
            return image;
        } catch (NoSuchAlgorithmException exception) {
            throw new IOException("设备不支持 SHA-256 校验。", exception);
        } finally {
            temporary.delete();
        }
    }
}
