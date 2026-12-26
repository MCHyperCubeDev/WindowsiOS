using System.Buffers.Binary;
using System.Net;
using System.Net.Sockets;
using System.Text;
using WindowsiOS_Desktop.Services;

using var cancel = new CancellationTokenSource(TimeSpan.FromSeconds(15));
using var listener = new TcpListener(IPAddress.Loopback, 0);
listener.Start();
using var client = new TcpClient();
await client.ConnectAsync(IPAddress.Loopback, ((IPEndPoint)listener.LocalEndpoint).Port, cancel.Token);
using var server = await listener.AcceptTcpClientAsync(cancel.Token);
var frames = new List<(byte[] Pixels, int Width, int Height)>();
var display = new QemuDisplay(client.GetStream(), (pixels, width, height) =>
{
    lock (frames) frames.Add(((byte[])pixels.Clone(), width, height));
});
Task run = display.RunAsync(cancel.Token);
NetworkStream stream = server.GetStream();
async Task<byte[]> Read(int size)
{
    var bytes = new byte[size];
    await stream.ReadExactlyAsync(bytes, cancel.Token);
    return bytes;
}
Task Write(byte[] bytes) => stream.WriteAsync(bytes, cancel.Token).AsTask();
int checks = 0;
void Check(bool condition, string name)
{
    if (!condition) throw new Exception(name);
    checks++;
    Console.WriteLine("PASS: " + name);
}
byte[] Rectangle(int x, int y, int width, int height, int encoding)
{
    var bytes = new byte[12];
    BinaryPrimitives.WriteUInt16BigEndian(bytes, (ushort)x);
    BinaryPrimitives.WriteUInt16BigEndian(bytes.AsSpan(2), (ushort)y);
    BinaryPrimitives.WriteUInt16BigEndian(bytes.AsSpan(4), (ushort)width);
    BinaryPrimitives.WriteUInt16BigEndian(bytes.AsSpan(6), (ushort)height);
    BinaryPrimitives.WriteInt32BigEndian(bytes.AsSpan(8), encoding);
    return bytes;
}
async Task Request()
{
    var request = await Read(10);
    Check(request[0] == 3 && request[1] <= 1, "client requests the next framebuffer update");
}

try
{
    await Write(Encoding.ASCII.GetBytes("RFB 003.008\n"));
    Check(Encoding.ASCII.GetString(await Read(12)) == "RFB 003.008\n", "RFB 3.8 negotiation");
    await Write([1, 1]);
    Check((await Read(1))[0] == 1, "local no-auth transport negotiated");
    await Write([0, 0, 0, 0]);
    await Read(1);
    var init = new byte[24];
    BinaryPrimitives.WriteUInt16BigEndian(init, 4);
    BinaryPrimitives.WriteUInt16BigEndian(init.AsSpan(2), 4);
    await Write(init);
    await Read(36); // SetPixelFormat followed by SetEncodings.
    await Request();

    var expected = Enumerable.Range(0, 64).Select(i => (byte)i).ToArray();
    await Write([0, 0, 0, 1]);
    await Write(Rectangle(0, 0, 4, 4, 0));
    await Write(expected[..17]);
    await Task.Delay(5, cancel.Token);
    await Write(expected[17..]);
    await Request();
    lock (frames)
        Check(frames.Count == 1 && frames[^1].Pixels.SequenceEqual(expected),
            "contiguous raw frame remains correct across fragmented network reads");

    await Write([0, 0, 0, 1]);
    await Write(Rectangle(0, 1, 4, 3, 1));
    await Write([0, 0, 0, 0]);
    Buffer.BlockCopy(expected, 0, expected, 16, 48);
    await Request();
    lock (frames)
        Check(frames.Count == 2 && frames[^1].Pixels.SequenceEqual(expected),
            "downward overlapping CopyRect preserves source rows");

    await Write([0, 0, 0, 2]);
    await Write(Rectangle(0, 0, 6, 3, -223));
    await Write(Rectangle(1, 1, 3, 1, 0));
    var patch = Enumerable.Repeat((byte)215, 12).ToArray();
    await Write(patch);
    expected = new byte[6 * 3 * 4];
    patch.CopyTo(expected, (6 + 1) * 4);
    await Request();
    lock (frames)
        Check(frames.Count == 3 && frames[^1].Width == 6 && frames[^1].Height == 3 &&
            frames[^1].Pixels.SequenceEqual(expected), "resize and partial raw rectangle share the new framebuffer");

    await Write([0, 0, 0, 0]);
    await Request();
    lock (frames) Check(frames.Count == 3, "empty updates do not publish or upload unchanged frames");

    await Write([0, 0, 0, 1]);
    await Write(Rectangle(6, 0, 1, 1, 0));
    bool rejected = false;
    try { await run; }
    catch (InvalidDataException) { rejected = true; }
    Check(rejected, "out-of-bounds update is rejected before reading pixel payload");
}
finally
{
    cancel.Cancel();
    client.Dispose();
    try { await run; }
    catch (Exception error) when (error is InvalidDataException or OperationCanceledException or IOException) { }
}
Console.WriteLine($"{checks} display protocol checks, 0 failures.");
