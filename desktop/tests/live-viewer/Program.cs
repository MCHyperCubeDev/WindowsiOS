using System.Diagnostics;
using System.Drawing.Imaging;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using WindowsiOS_Desktop.Services;

internal static class Program
{
    [STAThread]
    static void Main(string[] args)
    {
        ApplicationConfiguration.Initialize();
        try
        {
            string name = args.Length == 0 ? FindMapping() : args[0];
            Application.Run(new LiveView(name));
        }
        catch (Exception error) { MessageBox.Show(error.Message, "WindowsiOS live viewer"); }
    }

    [StructLayout(LayoutKind.Sequential)]
    struct UnicodeString { public ushort Length, MaximumLength; public nint Buffer; }
    [StructLayout(LayoutKind.Sequential)]
    struct ObjectAttributes
    {
        public int Length;
        public nint RootDirectory, ObjectName;
        public uint Attributes;
        public nint SecurityDescriptor, SecurityQualityOfService;
    }
    [DllImport("ntdll.dll")]
    static extern int NtOpenDirectoryObject(out nint handle, uint access, ref ObjectAttributes attributes);
    [DllImport("ntdll.dll")]
    static extern int NtQueryDirectoryObject(nint handle, nint buffer, uint size,
        [MarshalAs(UnmanagedType.U1)] bool single, [MarshalAs(UnmanagedType.U1)] bool restart,
        ref uint context, out uint returned);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(nint handle);

    static string FindMapping()
    {
        string path = $@"\Sessions\{Process.GetCurrentProcess().SessionId}\BaseNamedObjects";
        nint text = Marshal.StringToHGlobalUni(path);
        nint unicode = Marshal.AllocHGlobal(Marshal.SizeOf<UnicodeString>());
        nint buffer = Marshal.AllocHGlobal(65536);
        nint directory = 0;
        try
        {
            Marshal.StructureToPtr(new UnicodeString { Length = checked((ushort)(path.Length * 2)),
                MaximumLength = checked((ushort)((path.Length + 1) * 2)), Buffer = text }, unicode, false);
            var attributes = new ObjectAttributes { Length = Marshal.SizeOf<ObjectAttributes>(),
                ObjectName = unicode, Attributes = 0x40 };
            if (NtOpenDirectoryObject(out directory, 1, ref attributes) < 0)
                throw new IOException("Cannot list the current session's shared display mappings.");
            uint context = 0;
            bool restart = true;
            List<string> matches = [];
            while (NtQueryDirectoryObject(directory, buffer, 65536, true, restart, ref context, out _) >= 0)
            {
                restart = false;
                var entry = Marshal.PtrToStructure<UnicodeString>(buffer);
                string? name = Marshal.PtrToStringUni(entry.Buffer, entry.Length / 2);
                if (name?.StartsWith("WindowsiOS-QemuTest-", StringComparison.Ordinal) == true)
                    matches.Add("Local\\" + name);
            }
            return matches.Count == 1 ? matches[0] :
                throw new IOException($"Expected one active QEMU test display, found {matches.Count}.");
        }
        finally
        {
            if (directory != 0) CloseHandle(directory);
            Marshal.FreeHGlobal(buffer); Marshal.FreeHGlobal(unicode); Marshal.FreeHGlobal(text);
        }
    }
}

sealed class LiveView : Form
{
    const long FrameOffset = 267392;
    readonly MemoryMappedFile mapping;
    readonly MemoryMappedViewAccessor view;
    readonly System.Windows.Forms.Timer timer = new() { Interval = 16 };
    readonly PictureBox picture = new() { Dock = DockStyle.Fill, SizeMode = PictureBoxSizeMode.Zoom,
        BackColor = Color.Black };
    readonly HashSet<uint> held = [];
    ulong generation = ulong.MaxValue;
    byte[] pixels = [];
    Bitmap? image;

    public LiveView(string name)
    {
        mapping = MemoryMappedFile.OpenExisting(name, MemoryMappedFileRights.ReadWrite);
        view = mapping.CreateViewAccessor();
        if (view.ReadUInt32(0) != 0x4d564957 || view.ReadUInt32(4) != 1)
            throw new InvalidDataException("Unsupported shared display format.");
        Text = "WindowsiOS — Windows 11 实时画面";
        ClientSize = new(1100, 825);
        StartPosition = FormStartPosition.CenterScreen;
        KeyPreview = true;
        Controls.Add(picture);
        timer.Tick += (_, _) => RefreshFrame();
        Deactivate += (_, _) => ReleaseKeys();
        FormClosed += (_, _) =>
        {
            timer.Stop(); ReleaseKeys(); image?.Dispose(); view.Dispose(); mapping.Dispose(); timer.Dispose();
        };
        timer.Start();
    }

    void RefreshFrame()
    {
        ulong current = view.ReadUInt64(32);
        if (current == generation) return;
        int width = (int)view.ReadUInt32(48), height = (int)view.ReadUInt32(52);
        if (width is < 1 or > 4096 || height is < 1 or > 4096) return;
        int bytes = checked(width * height * 4);
        if (pixels.Length != bytes) pixels = new byte[bytes];
        view.ReadArray(FrameOffset, pixels, 0, bytes);
        if (current != view.ReadUInt64(32)) return;
        if (image?.Width != width || image.Height != height)
        {
            picture.Image = null; image?.Dispose();
            image = new(width, height, PixelFormat.Format32bppRgb);
            picture.Image = image;
        }
        var data = image.LockBits(new(0, 0, width, height), ImageLockMode.WriteOnly, PixelFormat.Format32bppRgb);
        try { Marshal.Copy(pixels, 0, data.Scan0, bytes); }
        finally { image.UnlockBits(data); }
        generation = current;
        picture.Invalidate();
    }

    void Send(uint usage, bool down)
    {
        if (usage == 0) return;
        uint head = view.ReadUInt32(68), tail = view.ReadUInt32(72);
        if (unchecked(head - tail) >= 256) return;
        long offset = 128 + head % 256 * 20;
        view.Write(offset, 1u); view.Write(offset + 4, usage); view.Write(offset + 8, down ? 1u : 0u);
        view.Write(offset + 12, 0u); view.Write(offset + 16, 0u);
        Thread.MemoryBarrier();
        view.Write(68, unchecked(head + 1));
    }
    void ReleaseKeys()
    {
        foreach (uint usage in held) Send(usage, false);
        held.Clear();
    }
    protected override bool ProcessCmdKey(ref Message msg, Keys keyData)
    {
        if (msg.Msg is 0x100 or 0x104) { Key(msg, true); return true; }
        return base.ProcessCmdKey(ref msg, keyData);
    }
    protected override void WndProc(ref Message message)
    {
        if (message.Msg is 0x101 or 0x105) { Key(message, false); return; }
        base.WndProc(ref message);
    }
    void Key(Message message, bool down)
    {
        long flags = message.LParam.ToInt64();
        uint usage = HidKeyboard.Usage((uint)message.WParam.ToInt64(),
            (uint)((flags >> 16) & 0xff), (flags & (1L << 24)) != 0);
        if (down) { if (held.Add(usage)) Send(usage, true); }
        else if (held.Remove(usage)) Send(usage, false);
    }
}
