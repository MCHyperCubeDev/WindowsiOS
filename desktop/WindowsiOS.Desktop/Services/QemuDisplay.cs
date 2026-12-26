using System.Buffers.Binary;
using System.Net.Sockets;
using System.Text;

namespace WindowsiOS_Desktop.Services;

// QEMU owns the machine and display. This client only transports its framebuffer.
internal sealed class QemuDisplay
{
    private const int MaxSide = 4096;
    private readonly NetworkStream _stream;
    private readonly Action<byte[], int, int> _frame;
    private byte[] _pixels = [];
    private int _width, _height;
    private readonly byte[] _scratch = new byte[24];

    internal QemuDisplay(NetworkStream stream, Action<byte[], int, int> frame)
    {
        _stream = stream;
        _frame = frame;
    }

    private async ValueTask ReadAsync(Memory<byte> bytes, CancellationToken cancellation) =>
        await _stream.ReadExactlyAsync(bytes, cancellation);

    private async ValueTask<byte> ByteAsync(CancellationToken cancellation)
    {
        await ReadAsync(_scratch.AsMemory(0, 1), cancellation);
        return _scratch[0];
    }

    private async ValueTask<int> LengthAsync(CancellationToken cancellation)
    {
        await ReadAsync(_scratch.AsMemory(0, 4), cancellation);
        uint value = BinaryPrimitives.ReadUInt32BigEndian(_scratch);
        if (value > 1024 * 1024) throw new InvalidDataException("RFB text exceeds limit.");
        return (int)value;
    }

    private void Resize(int width, int height)
    {
        if (width is < 1 or > MaxSide || height is < 1 or > MaxSide)
            throw new InvalidDataException("RFB framebuffer exceeds limit.");
        _width = width; _height = height;
        _pixels = new byte[checked(width * height * 4)];
    }

    private void Bounds(int x, int y, int width, int height)
    {
        if (x > _width || y > _height || width > _width - x || height > _height - y)
            throw new InvalidDataException("RFB rectangle exceeds framebuffer.");
    }

    internal async Task RunAsync(CancellationToken cancellation)
    {
        byte[] banner = new byte[12];
        await ReadAsync(banner, cancellation);
        if (Encoding.ASCII.GetString(banner) != "RFB 003.008\n")
            throw new InvalidDataException("QEMU must provide RFB 3.8.");
        await _stream.WriteAsync(banner, cancellation);
        int count = await ByteAsync(cancellation);
        byte[] types = new byte[count];
        await ReadAsync(types, cancellation);
        if (!types.Contains((byte)1)) throw new InvalidDataException("Private QEMU display rejected negotiation.");
        await _stream.WriteAsync(new byte[] { 1 }, cancellation);
        await ReadAsync(_scratch.AsMemory(0, 4), cancellation);
        if (BinaryPrimitives.ReadUInt32BigEndian(_scratch) != 0)
            throw new InvalidDataException("QEMU display negotiation failed.");
        await _stream.WriteAsync(new byte[] { 1 }, cancellation);
        await ReadAsync(_scratch, cancellation);
        Resize(BinaryPrimitives.ReadUInt16BigEndian(_scratch),
            BinaryPrimitives.ReadUInt16BigEndian(_scratch.AsSpan(2)));
        uint nameLength = BinaryPrimitives.ReadUInt32BigEndian(_scratch.AsSpan(20));
        if (nameLength > 4096) throw new InvalidDataException("RFB name exceeds limit.");
        await ReadAsync(new byte[nameLength], cancellation);
        // BGRX little endian, exactly the native presenter's XR24 format.
        await _stream.WriteAsync(new byte[] {
            0, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0,
            2, 0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 1, 255, 255, 255, 33 }, cancellation);
        await RequestAsync(false, cancellation);
        while (!cancellation.IsCancellationRequested)
        {
            int type = await ByteAsync(cancellation);
            if (type == 2) continue; // Bell.
            if (type == 3)
            {
                await ReadAsync(_scratch.AsMemory(0, 3), cancellation);
                await ReadAsync(new byte[await LengthAsync(cancellation)], cancellation);
                continue;
            }
            if (type != 0) throw new InvalidDataException($"Unsupported RFB message {type}.");
            await ReadAsync(_scratch.AsMemory(0, 3), cancellation);
            int rectangles = BinaryPrimitives.ReadUInt16BigEndian(_scratch.AsSpan(1));
            bool changed = false;
            for (int i = 0; i < rectangles; i++)
            {
                await ReadAsync(_scratch.AsMemory(0, 12), cancellation);
                int x = BinaryPrimitives.ReadUInt16BigEndian(_scratch);
                int y = BinaryPrimitives.ReadUInt16BigEndian(_scratch.AsSpan(2));
                int width = BinaryPrimitives.ReadUInt16BigEndian(_scratch.AsSpan(4));
                int height = BinaryPrimitives.ReadUInt16BigEndian(_scratch.AsSpan(6));
                int encoding = BinaryPrimitives.ReadInt32BigEndian(_scratch.AsSpan(8));
                if (encoding == -223)
                {
                    if (x != 0 || y != 0) throw new InvalidDataException("Invalid RFB resize.");
                    Resize(width, height);
                    changed = true;
                }
                else if (encoding == 0)
                {
                    Bounds(x, y, width, height);
                    if (x == 0 && width == _width)
                        await ReadAsync(_pixels.AsMemory(y * _width * 4, width * height * 4), cancellation);
                    else
                        for (int row = 0; row < height; row++)
                            await ReadAsync(_pixels.AsMemory(((y + row) * _width + x) * 4, width * 4), cancellation);
                    changed |= width != 0 && height != 0;
                }
                else if (encoding == 1)
                {
                    Bounds(x, y, width, height);
                    await ReadAsync(_scratch.AsMemory(0, 4), cancellation);
                    int sx = BinaryPrimitives.ReadUInt16BigEndian(_scratch);
                    int sy = BinaryPrimitives.ReadUInt16BigEndian(_scratch.AsSpan(2));
                    Bounds(sx, sy, width, height);
                    for (int row = 0; row < height; row++)
                    {
                        int dy = y > sy ? height - 1 - row : row;
                        Buffer.BlockCopy(_pixels, ((sy + dy) * _width + sx) * 4,
                            _pixels, ((y + dy) * _width + x) * 4, width * 4);
                    }
                    changed |= width != 0 && height != 0;
                }
                else throw new InvalidDataException($"Unsupported RFB encoding {encoding}.");
            }
            if (changed) _frame(_pixels, _width, _height);
            await RequestAsync(true, cancellation);
        }
    }

    private async Task RequestAsync(bool incremental, CancellationToken cancellation)
    {
        byte[] request = new byte[10];
        request[0] = 3; request[1] = incremental ? (byte)1 : (byte)0;
        BinaryPrimitives.WriteUInt16BigEndian(request.AsSpan(6), (ushort)_width);
        BinaryPrimitives.WriteUInt16BigEndian(request.AsSpan(8), (ushort)_height);
        await _stream.WriteAsync(request, cancellation);
    }
}
