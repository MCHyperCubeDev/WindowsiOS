using System.Buffers.Binary;

namespace WindowsiOS_Desktop.Services;

internal static class DiskImage
{
    internal static string Format(string path)
    {
        using var file = File.Open(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
        if (file.Length < 512) throw new InvalidDataException("Disk image is too small.");
        Span<byte> header = stackalloc byte[104];
        file.ReadExactly(header);
        if (header[..3].SequenceEqual("QFI"u8) && header[3] == 0xfb)
        {
            uint version = BinaryPrimitives.ReadUInt32BigEndian(header[4..]);
            uint clusterBits = BinaryPrimitives.ReadUInt32BigEndian(header[20..]);
            ulong size = BinaryPrimitives.ReadUInt64BigEndian(header[24..]);
            uint encryption = BinaryPrimitives.ReadUInt32BigEndian(header[32..]);
            if (version is not (2 or 3) || clusterBits is < 9 or > 21 || size < 512 ||
                size > long.MaxValue || size % 512 != 0 || encryption != 0)
                throw new InvalidDataException("Unsupported or invalid QCOW2 header.");
            return "qcow2";
        }
        if (header[..3].SequenceEqual("QFI"u8) || header[..8].SequenceEqual("vhdxfile"u8) ||
            file.Length % 512 != 0)
            throw new InvalidDataException("Unsupported disk image format.");
        return "raw";
    }
}
