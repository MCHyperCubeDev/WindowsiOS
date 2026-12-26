using System.Diagnostics;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Windows.ApplicationModel.Resources;

namespace WindowsiOS_Desktop.Services;

internal sealed class VmSession : IAsyncDisposable
{
    internal const int FrameOffset = 267392;
    private const int FrameCapacity = 4096 * 4096 * 4;
    private const int LogCapacity = 256 * 1024;
    private readonly MemoryMappedFile _mapping;
    private readonly MemoryMappedViewAccessor _view;
    private readonly Mutex _mutex;
    private readonly EventWaitHandle _cancel = new(false, EventResetMode.ManualReset);
    private readonly Process _process;
    private readonly QemuRuntime _runtime;
    private readonly Task _stderr;
    private readonly StringBuilder _errors = new();
    private Task? _render;
    private sealed record SurfaceSize(int Width, int Height, float ScaleX, float ScaleY);
    private SurfaceSize _surface = new(1, 1, 1, 1);
    private int _stopping;
    private bool _disposed;
    private string _renderError = string.Empty;
    private long _presents;
    private readonly object _disposeLock = new();
    private Task? _disposeTask;

    internal record Snapshot(uint State, uint ExitCode, ulong Pc, ulong Uptime,
        ulong Frames, uint Width, uint Height, string Log, bool Exited, string RenderError,
        long Presents, int SurfaceWidth, int SurfaceHeight);

    private VmSession(MemoryMappedFile mapping, MemoryMappedViewAccessor view, Mutex mutex, QemuRuntime runtime)
    {
        _mapping = mapping; _view = view; _mutex = mutex; _runtime = runtime; _process = runtime.Process;
        _stderr = DrainErrorsAsync();
    }

    internal static VmSession Start(VmConfiguration configuration)
    {
        var resources = new ResourceLoader();
        if (configuration.Validate() is { } error)
            throw new InvalidDataException(resources.GetString(error));
        var name = @"Local\WindowsiOS-" + Guid.NewGuid().ToString("N");
        var mapping = MemoryMappedFile.CreateNew(name, FrameOffset + FrameCapacity);
        MemoryMappedViewAccessor? view = null;
        Mutex? mutex = null;
        Process? process = null;
        try
        {
            view = mapping.CreateViewAccessor();
            mutex = new Mutex(false, name + "-mutex");
            view.Write(0, 0x4d564957u); view.Write(4, 1u);
            var runtime = QemuRuntime.Start(configuration, view, mutex);
            process = runtime.Process;
            return new VmSession(mapping, view, mutex, runtime);
        }
        catch
        {
            process?.Dispose(); mutex?.Dispose(); view?.Dispose(); mapping.Dispose();
            throw;
        }
    }

    private bool Enter(int timeout)
    {
        try { return _mutex.WaitOne(timeout); }
        catch (AbandonedMutexException) { return true; }
    }
    internal Snapshot? Read()
    {
        if (_disposed || !Enter(2)) return null;
        try
        {
            var count = Math.Min(_view.ReadUInt32(64), LogCapacity - 1u);
            var bytes = new byte[count];
            _view.ReadArray(5248, bytes, 0, bytes.Length);
            string errors;
            lock (_errors) errors = _errors.ToString();
            bool exited = _process.HasExited;
            uint exitCode = exited ? unchecked((uint)_process.ExitCode) : _view.ReadUInt32(12);
            uint state = _view.ReadUInt32(8);
            if (exited && state != 3) state = exitCode == 0 ? 2u : 3u;
            var surface = Volatile.Read(ref _surface);
            return new(state, exitCode,
                _view.ReadUInt64(16), _view.ReadUInt64(24), _view.ReadUInt64(32),
                _view.ReadUInt32(48), _view.ReadUInt32(52),
                Encoding.UTF8.GetString(bytes) + errors, exited, _renderError,
                Interlocked.Read(ref _presents), surface.Width, surface.Height);
        }
        finally { _mutex.ReleaseMutex(); }
    }
    internal void Input(uint type, uint a = 0, uint b = 0, uint c = 0, uint d = 0)
    {
        if (_disposed || Volatile.Read(ref _stopping) != 0 || !Enter(10)) return;
        try
        {
            uint head = _view.ReadUInt32(68), tail = _view.ReadUInt32(72);
            if (unchecked(head - tail) >= 255)
            {
                // Drop queued repeats and release held keys before accepting fresh input.
                _view.Write(72, head);
                _view.Write(128 + head % 256 * 20, 3u);
                head++;
            }
            long offset = 128 + head % 256 * 20;
            _view.Write(offset, type); _view.Write(offset + 4, a); _view.Write(offset + 8, b);
            _view.Write(offset + 12, c); _view.Write(offset + 16, d);
            _view.Write(68, unchecked(head + 1));
        }
        finally { _mutex.ReleaseMutex(); }
    }
    internal void Resize(int width, int height, float scaleX, float scaleY)
    {
        // Publish size and DPI together so the render thread never combines two layouts.
        Volatile.Write(ref _surface, new(Math.Clamp(width, 1, 16384), Math.Clamp(height, 1, 16384),
            scaleX, scaleY));
    }
    internal async Task SetPausedAsync(bool paused)
    {
        Input(3);
        await _runtime.CommandAsync(paused ? "stop" : "cont");
    }
    internal void Render(nint presenter) =>
        _render = Task.Factory.StartNew(() => RenderFrames(presenter),
            CancellationToken.None, TaskCreationOptions.LongRunning, TaskScheduler.Default);

    private unsafe void RenderFrames(nint presenter)
    {
        byte* shared = null;
        nint copy = Marshal.AllocHGlobal(FrameCapacity);
        _view.SafeMemoryMappedViewHandle.AcquirePointer(ref shared);
        try
        {
            ulong uploaded = ulong.MaxValue;
            while (!_cancel.WaitOne(0))
            {
                uint width = 0, height = 0, stride = 0, format = 0;
                ulong generation = 0;
                bool changed = false;
                if (Enter(2))
                {
                    try
                    {
                        width = _view.ReadUInt32(48); height = _view.ReadUInt32(52);
                        stride = _view.ReadUInt32(56); format = _view.ReadUInt32(60);
                        generation = _view.ReadUInt64(32);
                        long bytes = (long)stride * height;
                        if (width is > 0 and <= 4096 && height is > 0 and <= 4096 &&
                            stride >= width * 4 && bytes <= FrameCapacity)
                        {
                            changed = generation != uploaded;
                            if (changed) Buffer.MemoryCopy(shared + _view.PointerOffset + FrameOffset,
                                (void*)copy, FrameCapacity, bytes);
                        }
                        else width = 0;
                    }
                    finally { _mutex.ReleaseMutex(); }
                }
                if (width == 0)
                {
                    if (_process.HasExited) break;
                    _cancel.WaitOne(8);
                    continue;
                }
                int result = NativePresenter.Wait(presenter, _cancel.SafeWaitHandle.DangerousGetHandle());
                if (result == 1) break;
                Marshal.ThrowExceptionForHR(result);
                var surface = Volatile.Read(ref _surface);
                Marshal.ThrowExceptionForHR(NativePresenter.Resize(presenter,
                    (uint)surface.Width, (uint)surface.Height, surface.ScaleX, surface.ScaleY));
                Marshal.ThrowExceptionForHR(changed
                    ? NativePresenter.Ram(presenter, copy, width, height, stride, format)
                    : NativePresenter.Redraw(presenter));
                uploaded = generation;
                Interlocked.Increment(ref _presents);
                if (_process.HasExited) break;
            }
        }
        catch (Exception error) { _renderError = error.ToString(); }
        finally
        {
            _view.SafeMemoryMappedViewHandle.ReleasePointer();
            Marshal.FreeHGlobal(copy);
        }
    }
    private async Task DrainErrorsAsync()
    {
        while (await _process.StandardError.ReadLineAsync() is { } line)
        {
            lock (_errors)
            {
                _errors.AppendLine(line);
                if (_errors.Length > LogCapacity) _errors.Remove(0, _errors.Length - LogCapacity);
            }
        }
    }
    public ValueTask DisposeAsync()
    {
        lock (_disposeLock) return new(_disposeTask ??= StopAsync());
    }
    private async Task StopAsync()
    {
        if (Interlocked.Exchange(ref _stopping, 1) != 0) return;
        _cancel.Set();
        if (Enter(100))
        {
            try { _view.Write(76, 1u); }
            finally { _mutex.ReleaseMutex(); }
        }
        await _runtime.DisposeAsync();
        if (_render != null) await _render;
        await _stderr;
        _disposed = true;
        _process.Dispose(); _view.Dispose(); _mapping.Dispose(); _mutex.Dispose(); _cancel.Dispose();
    }
}

internal static class NativePresenter
{
    private const string Library = "windowsios_present.dll";
    [DllImport(Library, EntryPoint = "hv_desktop_present_create", CallingConvention = CallingConvention.Cdecl)]
    internal static extern int Create(out nint presenter, out nint swapchain);
    [DllImport(Library, EntryPoint = "hv_desktop_present_attach", CallingConvention = CallingConvention.Cdecl)]
    internal static extern int Attach(nint panel, nint swapchain);
    [DllImport(Library, EntryPoint = "hv_desktop_present_destroy", CallingConvention = CallingConvention.Cdecl)]
    internal static extern void Destroy(nint presenter);
    [DllImport(Library, EntryPoint = "hv_desktop_present_output", CallingConvention = CallingConvention.Cdecl)]
    internal static extern int Output(nint presenter, nint window);
    [DllImport(Library, EntryPoint = "hv_desktop_present_wait", CallingConvention = CallingConvention.Cdecl)]
    internal static extern int Wait(nint presenter, nint cancel);
    [DllImport(Library, EntryPoint = "hv_desktop_present_resize", CallingConvention = CallingConvention.Cdecl)]
    internal static extern int Resize(nint presenter, uint width, uint height, float scaleX, float scaleY);
    [DllImport(Library, EntryPoint = "hv_desktop_present_ram", CallingConvention = CallingConvention.Cdecl)]
    internal static extern int Ram(nint presenter, nint pixels, uint width, uint height, uint stride, uint format);
    [DllImport(Library, EntryPoint = "hv_desktop_present_redraw", CallingConvention = CallingConvention.Cdecl)]
    internal static extern int Redraw(nint presenter);
}
