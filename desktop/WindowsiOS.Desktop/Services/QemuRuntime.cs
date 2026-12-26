using System.Diagnostics;
using System.Collections.Concurrent;
using System.IO.MemoryMappedFiles;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Text.Json;

namespace WindowsiOS_Desktop.Services;

internal sealed class QemuRuntime : IAsyncDisposable
{
    private readonly ProcessJob _job = new();
    private readonly object _disposeLock = new();
    private readonly MemoryMappedViewAccessor _view;
    private readonly Mutex _mutex;
    private readonly TcpListener _displayListener = new(IPAddress.Loopback, 0);
    private readonly TcpListener _serialListener = new(IPAddress.Loopback, 0);
    private readonly TcpListener _monitorListener = new(IPAddress.Loopback, 0);
    private readonly CancellationTokenSource _cancel = new();
    private readonly StringBuilder _log = new();
    private readonly UartLog _uart = new();
    private readonly SemaphoreSlim _writer = new(1);
    private readonly TaskCompletionSource _ready = new(TaskCreationOptions.RunContinuationsAsynchronously);
    private readonly HashSet<string> _keys = [];
    private readonly Stopwatch _uptime = Stopwatch.StartNew();
    private readonly Task _work;
    private TcpClient? _display, _serial, _monitor;
    private StreamWriter? _monitorWriter;
    private readonly ConcurrentDictionary<int, TaskCompletionSource<JsonElement>> _pending = new();
    private int _commandId;
    internal Process Process { get; }
    private uint _buttons, _pointerX, _pointerY;
    private int _quitting;
    private volatile bool _menuShown;
    private bool _failed;
    private Task? _disposeTask;

    private QemuRuntime(VmConfiguration config, MemoryMappedViewAccessor view, Mutex mutex,
        string executable, string firmware, string directory)
    {
        _view = view; _mutex = mutex;
        Process? process = null;
        try
        {
            _displayListener.Start(1); _serialListener.Start(1); _monitorListener.Start(1);
            var start = CreateStart(config, executable, firmware, directory,
                ((IPEndPoint)_displayListener.LocalEndpoint).Port,
                ((IPEndPoint)_serialListener.LocalEndpoint).Port,
                ((IPEndPoint)_monitorListener.LocalEndpoint).Port);
            Process = process = Process.Start(start) ?? throw new IOException("Could not start QEMU.");
            _job.Attach(Process);
            Append("[QEMU] " + executable + Environment.NewLine +
                "[QEMU] Full ARM64 machine, TCG; display transport RFB; 3D renderer pending." + Environment.NewLine +
                $"[QEMU] RAM={config.MemoryMiB} MiB, vCPUs={config.CpuCount}, TCG tb-size={config.JitMiB} MiB." + Environment.NewLine);
            _work = Task.Run(() => RunAsync(config));
        }
        catch
        {
            try
            {
                if (process != null)
                {
                    try { if (!process.HasExited) process.Kill(true); }
                    finally { process.Dispose(); }
                }
            }
            finally
            {
                _job.Dispose();
                _displayListener.Stop(); _serialListener.Stop(); _monitorListener.Stop();
            }
            throw;
        }
    }

    internal static QemuRuntime Start(VmConfiguration config, MemoryMappedViewAccessor view, Mutex mutex,
        string? runtimeDirectory = null, string? stateDirectory = null)
    {
        runtimeDirectory ??= AppContext.BaseDirectory;
        stateDirectory ??= VmConfiguration.DirectoryPath;
        string executable = QemuInstallation.Resolve(config.QemuPath, runtimeDirectory);
        string firmware = Path.Combine(runtimeDirectory, "firmware", "QEMU_EFI.fd");
        if (!File.Exists(firmware)) throw new FileNotFoundException("QEMU firmware is missing.", firmware);
        Directory.CreateDirectory(stateDirectory);
        return new(config, view, mutex, executable, firmware, stateDirectory);
    }

    internal static ProcessStartInfo CreateStart(VmConfiguration config, string executable, string firmware,
        string directory, int displayPort, int serialPort, int monitorPort)
    {
        var start = new ProcessStartInfo(executable)
        {
            WorkingDirectory = Path.GetDirectoryName(executable)!,
            UseShellExecute = false, CreateNoWindow = true,
            RedirectStandardError = true,
            StandardErrorEncoding = Encoding.UTF8,
        };
        void Add(params string[] values) { foreach (string value in values) start.ArgumentList.Add(value); }
        void Block(string id, string path, bool readOnly, string format = "raw")
        {
            Add("-blockdev", JsonSerializer.Serialize(new Dictionary<string, object>
            {
                ["driver"] = format, ["node-name"] = id, ["read-only"] = readOnly,
                ["file"] = new Dictionary<string, object> { ["driver"] = "file", ["filename"] = Path.GetFullPath(path) },
            }));
        }
        string code = Path.Combine(directory, "QEMU_CODE.fd");
        string vars = Path.Combine(directory, "QEMU_VARS.fd");
        if (!File.Exists(code))
        {
            using var source = File.OpenRead(firmware);
            using var destination = new FileStream(code, FileMode.CreateNew, FileAccess.Write, FileShare.None);
            source.CopyTo(destination); destination.SetLength(64L << 20);
        }
        if (new FileInfo(code).Length != 64L << 20) throw new InvalidDataException("Invalid QEMU firmware size.");
        if (!File.Exists(vars))
        {
            using var destination = new FileStream(vars, FileMode.CreateNew, FileAccess.Write, FileShare.None);
            destination.SetLength(64L << 20);
        }
        if (new FileInfo(vars).Length != 64L << 20) throw new InvalidDataException("Invalid QEMU variables size.");
        Block("firmware", code, true); Block("variables", vars, false);
        Add("-machine", "virt,gic-version=3,pflash0=firmware,pflash1=variables",
            "-cpu", "cortex-a76", "-accel", $"tcg,thread=multi,tb-size={config.JitMiB}",
            "-smp", config.CpuCount.ToString(System.Globalization.CultureInfo.InvariantCulture),
            "-m", config.MemoryMiB.ToString(System.Globalization.CultureInfo.InvariantCulture),
            "-S", "-nodefaults", "-device", "ramfb", "-device", "qemu-xhci,id=xhci",
            "-device", "usb-kbd,bus=xhci.0", "-device", "usb-tablet,bus=xhci.0",
            "-display", "none", "-vnc", $"127.0.0.1:{displayPort},reverse=on",
            "-chardev", $"socket,id=uart,host=127.0.0.1,port={serialPort},server=off",
            "-serial", "chardev:uart",
            "-chardev", $"socket,id=monitor,host=127.0.0.1,port={monitorPort},server=off",
            "-qmp", "chardev:monitor", "-rtc", "base=utc,clock=host",
            "-boot", config.FirmwareMenu ? "menu=on" : "menu=off");
        if (config.NetworkEnabled)
        {
            string forwards = string.Concat(PortForward.Parse(config.PortForwards).Select(rule => "," + rule.QemuArgument));
            Add("-netdev", "user,id=net" + forwards, "-device", "virtio-net-pci,netdev=net,romfile=");
        }
        if (config.AudioEnabled)
            Add("-audiodev", "dsound,id=audio", "-device", "intel-hda,id=hda",
                "-device", "hda-output,bus=hda.0,audiodev=audio");
        if (config.IsoPath.Length != 0)
        {
            Block("cdrom", config.IsoPath, true);
            Add("-device", "usb-bot,id=installer-usb,bus=xhci.0",
                "-device", "scsi-cd,id=installer-cd,bus=installer-usb.0,drive=cdrom,bootindex=1");
        }
        if (config.DiskPath.Length != 0)
        {
            Block("system", config.DiskPath, config.DiskReadOnly, DiskImage.Format(config.DiskPath));
            Add("-device", "nvme,drive=system,serial=WindowsiOS,bootindex=2");
        }
        return start;
    }

    private bool Enter(int timeout)
    {
        try { return _mutex.WaitOne(timeout); }
        catch (AbandonedMutexException) { return true; }
    }

    private void Append(string text)
    {
        lock (_log)
        {
            _log.Append(text);
            if (_log.Length > 60000) _log.Remove(0, _log.Length - 60000);
            if (!Enter(50)) return;
            try
            {
                byte[] bytes = Encoding.UTF8.GetBytes(_log.ToString());
                _view.WriteArray(5248, bytes, 0, bytes.Length);
                _view.Write(64, (uint)bytes.Length);
            }
            finally { _mutex.ReleaseMutex(); }
        }
    }

    private async Task WriteCommandAsync(string execute, object? arguments, int id)
    {
        await _writer.WaitAsync(_cancel.Token);
        try
        {
            var command = new Dictionary<string, object> { ["execute"] = execute, ["id"] = id };
            if (arguments != null) command["arguments"] = arguments;
            string message = JsonSerializer.Serialize(command);
            var writer = _monitorWriter ?? throw new IOException("QEMU monitor is not connected.");
            await writer.WriteLineAsync(message.AsMemory(), _cancel.Token);
            await writer.FlushAsync(_cancel.Token);
        }
        finally { _writer.Release(); }
    }

    internal async Task<JsonElement> CommandAsync(string execute, object? arguments = null)
    {
        await _ready.Task.WaitAsync(TimeSpan.FromSeconds(20), _cancel.Token);
        int id = Interlocked.Increment(ref _commandId);
        var completion = new TaskCompletionSource<JsonElement>(TaskCreationOptions.RunContinuationsAsynchronously);
        if (!_pending.TryAdd(id, completion)) throw new InvalidOperationException("Duplicate QMP request.");
        try
        {
            await WriteCommandAsync(execute, arguments, id);
            return await completion.Task.WaitAsync(TimeSpan.FromSeconds(10), _cancel.Token);
        }
        finally { _pending.TryRemove(id, out _); }
    }

    private async Task MonitorAsync()
    {
        try
        {
            _monitor = await _monitorListener.AcceptTcpClientAsync(_cancel.Token);
            _monitor.NoDelay = true;
            var stream = _monitor.GetStream();
            using var reader = new StreamReader(stream, Encoding.UTF8, leaveOpen: true);
            _monitorWriter = new StreamWriter(stream, new UTF8Encoding(false), leaveOpen: true);
            while (await reader.ReadLineAsync(_cancel.Token) is { } line)
            {
                using var document = JsonDocument.Parse(line);
                var root = document.RootElement;
                if (root.TryGetProperty("QMP", out _))
                    await WriteCommandAsync("qmp_capabilities", null, 0);
                else if (root.TryGetProperty("id", out var request))
                {
                    int id = request.GetInt32();
                    if (root.TryGetProperty("error", out var error))
                    {
                        var failure = new IOException(error.GetRawText());
                        Append("[QMP] " + error.GetRawText() + Environment.NewLine);
                        if (id == 0) _ready.TrySetException(failure);
                        else if (_pending.TryRemove(id, out var pending)) pending.TrySetException(failure);
                    }
                    else if (root.TryGetProperty("return", out var result))
                    {
                        if (id == 0) _ready.TrySetResult();
                        else if (_pending.TryRemove(id, out var pending)) pending.TrySetResult(result.Clone());
                    }
                }
                else if (root.TryGetProperty("event", out var name))
                {
                    Append("[QMP] " + name.GetString() + Environment.NewLine);
                    if (name.GetString() is "STOP" or "RESUME" && Enter(50))
                    {
                        try { _view.Write(8, name.GetString() == "STOP" ? 4u : 1u); }
                        finally { _mutex.ReleaseMutex(); }
                    }
                }
            }
        }
        finally
        {
            var error = new IOException("QEMU monitor closed.");
            _ready.TrySetException(error);
            foreach (var pending in _pending.Values) pending.TrySetException(error);
        }
    }

    private async Task SerialAsync()
    {
        _serial = await _serialListener.AcceptTcpClientAsync(_cancel.Token);
        using var reader = new StreamReader(_serial.GetStream(), Encoding.UTF8);
        char[] buffer = new char[1024];
        int count;
        while ((count = await reader.ReadAsync(buffer, _cancel.Token)) != 0)
        {
            string text = _uart.Decode(buffer.AsSpan(0, count));
            Append(text);
            lock (_log) _menuShown |= _log.ToString().Contains("\"UiApp\"", StringComparison.Ordinal);
        }
    }

    private async Task DisplayAsync()
    {
        _display = await _displayListener.AcceptTcpClientAsync(_cancel.Token);
        _display.NoDelay = true;
        var display = new QemuDisplay(_display.GetStream(), (pixels, width, height) =>
        {
            while (!Enter(20)) { if (_cancel.IsCancellationRequested) return; }
            try
            {
                _view.WriteArray(VmSession.FrameOffset, pixels, 0, pixels.Length);
                _view.Write(48, (uint)width); _view.Write(52, (uint)height);
                _view.Write(56, (uint)width * 4); _view.Write(60, 0x34325258u);
                _view.Write(32, _view.ReadUInt64(32) + 1);
            }
            finally { _mutex.ReleaseMutex(); }
        });
        await display.RunAsync(_cancel.Token);
    }

    private async Task InputAsync(VmConfiguration config)
    {
        double nextEscape = 1;
        while (!Process.HasExited)
        {
            var commands = new List<(uint Type, uint A, uint B, uint C, uint D)>();
            bool stop = false;
            if (Enter(5))
            {
                try
                {
                    _view.Write(24, (ulong)_uptime.ElapsedMilliseconds);
                    stop = _view.ReadUInt32(76) != 0;
                    uint head = _view.ReadUInt32(68), tail = _view.ReadUInt32(72);
                    while (head != tail && commands.Count < 256)
                    {
                        long offset = 128 + tail % 256 * 20;
                        commands.Add((_view.ReadUInt32(offset), _view.ReadUInt32(offset + 4),
                            _view.ReadUInt32(offset + 8), _view.ReadUInt32(offset + 12), _view.ReadUInt32(offset + 16)));
                        tail++;
                    }
                    _view.Write(72, tail);
                }
                finally { _mutex.ReleaseMutex(); }
            }
            if (stop) { Interlocked.Exchange(ref _quitting, 1); await CommandAsync("quit"); return; }
            foreach (var (type, a, b, c, d) in commands)
            {
                if (type == 1 && QemuKeyboard.Qcode(a) is { } key)
                {
                    bool down = b != 0;
                    if (down ? _keys.Add(key) : _keys.Remove(key)) await KeyAsync(key, down);
                }
                else if (type == 2) await PointerAsync(a, b, c, unchecked((int)d));
                else if (type == 3) await ReleaseAsync();
                else if (type == 4) await CommandAsync("send-key", new { keys = new[] { new { type = "qcode", data = "esc" } } });
                else if (type == 8) await PointerAsync(_pointerX, _pointerY, 0, 0);
            }
            if (config.FirmwareMenu && !_menuShown && _uptime.Elapsed.TotalSeconds is < 30 &&
                _uptime.Elapsed.TotalSeconds >= nextEscape)
            {
                await CommandAsync("send-key", new Dictionary<string, object>
                {
                    ["keys"] = new[] { new { type = "qcode", data = "esc" } }, ["hold-time"] = 100,
                });
                nextEscape += 0.5;
            }
            await Task.Delay(8, _cancel.Token);
        }
    }

    private Task KeyAsync(string key, bool down) => CommandAsync("input-send-event", new
    {
        events = new[] { new { type = "key", data = new { down, key = new { type = "qcode", data = key } } } },
    });

    private async Task ReleaseAsync()
    {
        foreach (string key in _keys.ToArray()) await KeyAsync(key, false);
        _keys.Clear();
        await PointerAsync(_pointerX, _pointerY, 0, 0);
    }

    private async Task PointerAsync(uint x, uint y, uint buttons, int wheel)
    {
        var events = new List<object>
        {
            new { type = "abs", data = new { axis = "x", value = (int)Math.Min(x, 32767) } },
            new { type = "abs", data = new { axis = "y", value = (int)Math.Min(y, 32767) } },
        };
        string[] names = ["left", "right", "middle"];
        for (int i = 0; i < names.Length; i++)
            if (((buttons ^ _buttons) & (1u << i)) != 0)
                events.Add(new { type = "btn", data = new { button = names[i], down = (buttons & (1u << i)) != 0 } });
        for (int i = 0; i < Math.Min(Math.Abs((long)wheel), 127); i++)
        {
            string button = wheel > 0 ? "wheel-up" : "wheel-down";
            events.Add(new { type = "btn", data = new { button, down = true } });
            events.Add(new { type = "btn", data = new { button, down = false } });
        }
        _buttons = buttons;
        _pointerX = Math.Min(x, 32767); _pointerY = Math.Min(y, 32767);
        await CommandAsync("input-send-event", new { events });
    }

    private async Task RunAsync(VmConfiguration config)
    {
        Task monitor = MonitorAsync(), serial = SerialAsync(), display = DisplayAsync();
        Task? input = null;
        Task exit = Process.WaitForExitAsync();
        try
        {
            await _ready.Task.WaitAsync(TimeSpan.FromSeconds(20), _cancel.Token);
            await CommandAsync("cont");
            if (Enter(50))
            {
                try { _view.Write(8, 1u); }
                finally { _mutex.ReleaseMutex(); }
            }
            input = InputAsync(config);
            Task ended = await Task.WhenAny(exit, monitor, serial, display, input);
            if (ended != exit && Volatile.Read(ref _quitting) == 0)
            {
                // Normal guest power-off may close a socket just before process exit.
                if (await Task.WhenAny(exit, Task.Delay(250)) != exit)
                {
                    await ended;
                    throw new IOException("QEMU connection closed while the VM was running.");
                }
            }
            await exit;
        }
        catch (Exception error) when (!_cancel.IsCancellationRequested)
        {
            _failed = true;
            Append("[QEMU] " + error + Environment.NewLine);
            if (!Process.HasExited) Process.Kill(true);
            await exit;
        }
        finally
        {
            _cancel.Cancel(); _display?.Dispose(); _serial?.Dispose(); _monitor?.Dispose();
            _displayListener.Stop(); _serialListener.Stop(); _monitorListener.Stop();
            try { await Task.WhenAll(new[] { monitor, serial, display, input ?? Task.CompletedTask }); }
            catch (Exception) { /* Primary error was recorded above; cancellation closes transports. */ }
            if (Enter(50))
            {
                try
                {
                    _view.Write(8, !_failed && Process.ExitCode == 0 ? 2u : 3u);
                    _view.Write(12, unchecked((uint)Process.ExitCode));
                }
                finally { _mutex.ReleaseMutex(); }
            }
            _job.Dispose();
        }
    }

    public ValueTask DisposeAsync()
    {
        lock (_disposeLock) return new(_disposeTask ??= DisposeCoreAsync());
    }

    private async Task DisposeCoreAsync()
    {
        if (!Process.HasExited)
        {
            try { Interlocked.Exchange(ref _quitting, 1); await CommandAsync("quit"); }
            catch (Exception error) when (error is IOException or TimeoutException or OperationCanceledException)
            { Append("[QEMU] Quit: " + error.Message + Environment.NewLine); }
            await Task.WhenAny(Process.WaitForExitAsync(), Task.Delay(5000));
            if (!Process.HasExited) Process.Kill(true);
        }
        await _work;
        _cancel.Dispose(); _writer.Dispose();
    }
}
