using System.Globalization;
using System.Runtime.InteropServices;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.Windows.ApplicationModel.Resources;
using Windows.ApplicationModel.DataTransfer;
using Windows.Storage.Pickers;
using WindowsiOS_Desktop.Services;

namespace WindowsiOS_Desktop;

public sealed partial class MainPage : Page
{
    private readonly ResourceLoader _resources = new();
    private readonly DispatcherTimer _timer = new() { Interval = TimeSpan.FromMilliseconds(250) };
    private VmSession? _session;
    private nint _presenter;
    private string _lastLog = string.Empty, _clearPrefix = string.Empty;
    private uint _guestWidth, _guestHeight;
    private bool _busy;
    private MainWindow? _window;
    private Task? _cleanup;

    public MainPage()
    {
        InitializeComponent();
        try
        {
            var config = VmConfiguration.Load(VmConfiguration.SettingsPath);
            IsoPath.Text = config.IsoPath;
            DiskPath.Text = config.DiskPath;
            DiskReadOnly.IsChecked = config.DiskReadOnly;
            MemorySize.Value = config.MemoryMiB;
            JitSize.Value = config.JitMiB;
            CpuCount.Value = config.CpuCount;
            QemuPath.Text = config.QemuPath;
            AudioEnabled.IsChecked = config.AudioEnabled;
            NetworkEnabled.IsChecked = config.NetworkEnabled;
            PortForwards.Text = config.PortForwards;
            FirmwareMenu.IsChecked = config.FirmwareMenu;
        }
        catch (Exception error) { StatusText.Text = Text("ErrorStatus", error.Message); }
        _timer.Tick += (_, _) => Refresh();
        Loaded += (_, _) =>
        {
            _window = (MainWindow)((App)Application.Current).MainWindow!;
            _window.Activated += WindowActivated;
            _window.Closed += WindowClosed;
        };
    }
    private string Text(string key, params object[] values) =>
        string.Format(CultureInfo.CurrentCulture, _resources.GetString(key), values);

    private async void StartVm(object sender, RoutedEventArgs args)
    {
        if (_busy || _session != null) return;
        _busy = true;
        SetRunning(true);
        try
        {
            var configuration = Configuration();
            if (configuration.Validate() is { } errorKey)
                throw new InvalidDataException(Text(errorKey));
            configuration.Save(VmConfiguration.SettingsPath);
            _cleanup = null;
            Marshal.ThrowExceptionForHR(NativePresenter.Create(out _presenter, out var chain));
            nint panel = WinRT.MarshalInspectable<SwapChainPanel>.FromManaged(VmSurface);
            try { Marshal.ThrowExceptionForHR(NativePresenter.Attach(panel, chain)); }
            finally { WinRT.MarshalInspectable<SwapChainPanel>.DisposeAbi(panel); }
            if (_window != null)
                Marshal.ThrowExceptionForHR(NativePresenter.Output(_presenter, WinRT.Interop.WindowNative.GetWindowHandle(_window)));
            _session = VmSession.Start(configuration);
            ConfigurationPanel.IsExpanded = false;
            Resize();
            _session.Render(_presenter);
            _timer.Start();
            StatusText.Text = Text("StartingStatus");
            DisplayHint.Text = Text("WaitingFrame");
            _lastLog = _clearPrefix = string.Empty;
            LogBox.Text = string.Empty;
            DisplayInput.Focus(FocusState.Programmatic);
        }
        catch (Exception error)
        {
            StatusText.Text = Text("ErrorStatus", error.Message);
            LogBox.Text = error.ToString();
            await CleanupAsync();
        }
        finally { _busy = false; }
    }
    private void SetRunning(bool running)
    {
        StartButton.IsEnabled = !running;
        StopButton.IsEnabled = EscapeButton.IsEnabled = PauseButton.IsEnabled = running;
        IsoPath.IsEnabled = BrowseButton.IsEnabled = FirmwareMenu.IsEnabled = !running;
        ConfigurationPanel.IsEnabled = !running;
    }
    private void Refresh()
    {
        var state = _session?.Read();
        if (state == null) return;
        _guestWidth = state.Width; _guestHeight = state.Height;
        DisplayHint.Visibility = state.Frames > 0 ? Visibility.Collapsed : Visibility.Visible;
        string label = Text(state.Exited ? (state.State == 3 ? "Failed" : "Stopped") :
            state.State == 0 ? "Starting" : state.State == 4 ? "Paused" : "Running");
        PauseButton.Label = Text(state.State == 4 ? "ResumeLabel" : "PauseLabel");
        PauseButton.IsEnabled = !state.Exited && state.State is 1 or 4 && !_busy;
        StatusText.Text = Text("RuntimeStatus", label, state.Uptime / 1000.0,
            state.Pc.ToString("X", CultureInfo.InvariantCulture), state.Width, state.Height, state.Frames,
            state.Presents, state.SurfaceWidth, state.SurfaceHeight);
        if (state.RenderError.Length != 0) StatusText.Text = Text("ErrorStatus", state.RenderError);
        if (state.Exited && state.State == 3)
            StatusText.Text += Text("ExitCode", state.ExitCode.ToString("X8", CultureInfo.InvariantCulture));
        var log = state.Log;
        if (log == _lastLog) return;
        _lastLog = log;
        if (_clearPrefix.Length != 0 && log.StartsWith(_clearPrefix, StringComparison.Ordinal)) log = log[_clearPrefix.Length..];
        LogBox.Text = log;
        if (FollowLog.IsChecked == true) LogBox.SelectionStart = LogBox.Text.Length;
    }
    private async void StopVm(object sender, RoutedEventArgs args)
    {
        if (_busy) return;
        _busy = true;
        StopButton.IsEnabled = false;
        StatusText.Text = Text("StoppingStatus");
        try { await CleanupAsync(); StatusText.Text = Text("Stopped"); }
        catch (Exception error) { StatusText.Text = Text("ErrorStatus", error.Message); }
        finally { _busy = false; }
    }
    private async void PauseVm(object sender, RoutedEventArgs args)
    {
        if (_busy || _session?.Read() is not { State: 1 or 4 } state) return;
        _busy = true;
        PauseButton.IsEnabled = false;
        try { await _session.SetPausedAsync(state.State != 4); }
        catch (Exception error) { StatusText.Text = Text("ErrorStatus", error.Message); }
        finally { _busy = false; Refresh(); }
    }
    private Task CleanupAsync() => _cleanup ??= CleanupCoreAsync();
    private async Task CleanupCoreAsync()
    {
        _timer.Stop();
        if (_session != null) { await _session.DisposeAsync(); _session = null; }
        if (_presenter != 0)
        {
            nint panel = WinRT.MarshalInspectable<SwapChainPanel>.FromManaged(VmSurface);
            try { NativePresenter.Attach(panel, 0); }
            finally { WinRT.MarshalInspectable<SwapChainPanel>.DisposeAbi(panel); }
            NativePresenter.Destroy(_presenter);
            _presenter = 0;
        }
        SetRunning(false);
        DisplayHint.Visibility = Visibility.Visible;
        DisplayHint.Text = Text("DisplayReady");
    }
    private async void BrowseIso(object sender, RoutedEventArgs args)
    {
        if (_window == null) return;
        var picker = new FileOpenPicker();
        WinRT.Interop.InitializeWithWindow.Initialize(picker, WinRT.Interop.WindowNative.GetWindowHandle(_window));
        picker.FileTypeFilter.Add(".iso");
        if (await picker.PickSingleFileAsync() is { } file) IsoPath.Text = file.Path;
    }
    private VmConfiguration Configuration() => new()
    {
        IsoPath = IsoPath.Text.Trim(), DiskPath = DiskPath.Text.Trim(),
        QemuPath = QemuPath.Text.Trim(),
        DiskReadOnly = DiskReadOnly.IsChecked == true, FirmwareMenu = FirmwareMenu.IsChecked == true,
        MemoryMiB = double.IsFinite(MemorySize.Value) ? checked((int)MemorySize.Value) : 0,
        JitMiB = double.IsFinite(JitSize.Value) ? checked((int)JitSize.Value) : 0,
        CpuCount = double.IsFinite(CpuCount.Value) ? checked((int)CpuCount.Value) : 0,
        AudioEnabled = AudioEnabled.IsChecked == true, NetworkEnabled = NetworkEnabled.IsChecked == true,
        PortForwards = PortForwards.Text.Trim(),
    };
    private async void BrowseQemu(object sender, RoutedEventArgs args)
    {
        if (_window == null) return;
        var picker = new FileOpenPicker();
        WinRT.Interop.InitializeWithWindow.Initialize(picker, WinRT.Interop.WindowNative.GetWindowHandle(_window));
        picker.FileTypeFilter.Add(".exe");
        if (await picker.PickSingleFileAsync() is { } file) QemuPath.Text = file.Path;
    }
    private async void BrowseDisk(object sender, RoutedEventArgs args)
    {
        if (_window == null) return;
        var picker = new FileOpenPicker();
        WinRT.Interop.InitializeWithWindow.Initialize(picker, WinRT.Interop.WindowNative.GetWindowHandle(_window));
        picker.FileTypeFilter.Add(".img"); picker.FileTypeFilter.Add(".raw"); picker.FileTypeFilter.Add(".qcow2");
        if (await picker.PickSingleFileAsync() is { } file) DiskPath.Text = file.Path;
    }
    private async void CreateDisk(object sender, RoutedEventArgs args)
    {
        if (_window == null || _busy) return;
        var size = new NumberBox { Header = Text("DiskSize"), Minimum = 1, Maximum = 2048, Value = 64,
            SpinButtonPlacementMode = NumberBoxSpinButtonPlacementMode.Inline };
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(size, Text("DiskSize"));
        var dialog = new ContentDialog
        {
            XamlRoot = XamlRoot, Title = Text("CreateDiskTitle"), Content = size,
            PrimaryButtonText = Text("ChooseDiskLocation"), CloseButtonText = Text("Cancel"),
        };
        if (await dialog.ShowAsync() != ContentDialogResult.Primary || !double.IsFinite(size.Value)) return;
        var picker = new FileSavePicker();
        WinRT.Interop.InitializeWithWindow.Initialize(picker, WinRT.Interop.WindowNative.GetWindowHandle(_window));
        picker.SuggestedFileName = "windows";
        picker.FileTypeChoices.Add(Text("RawDiskFile"), new List<string> { ".img" });
        if (await picker.PickSaveFileAsync() is not { } file) return;
        int sizeGiB = checked((int)size.Value);
        _busy = true; ConfigurationPanel.IsEnabled = StartButton.IsEnabled = false;
        try
        {
            // The picker creates an empty placeholder; open it exclusively and size only that file.
            await Task.Run(() => VmConfiguration.CreateDiskPlaceholder(file.Path, sizeGiB));
            DiskPath.Text = file.Path; DiskReadOnly.IsChecked = false;
            StatusText.Text = Text("DiskCreated", file.Path);
        }
        catch (Exception error) { StatusText.Text = Text("ErrorStatus", error.Message); }
        finally { _busy = false; ConfigurationPanel.IsEnabled = StartButton.IsEnabled = true; }
    }
    private void SendEscape(object sender, RoutedEventArgs args) => _session?.Input(4);
    private void ClearLog(object sender, RoutedEventArgs args) { _clearPrefix = _lastLog; LogBox.Text = string.Empty; }
    private void CopyLog(object sender, RoutedEventArgs args)
    {
        var data = new DataPackage(); data.SetText(LogBox.Text); Clipboard.SetContent(data);
    }
    private async void ExportLog(object sender, RoutedEventArgs args)
    {
        if (_window == null) return;
        var picker = new FileSavePicker();
        WinRT.Interop.InitializeWithWindow.Initialize(picker, WinRT.Interop.WindowNative.GetWindowHandle(_window));
        picker.SuggestedFileName = "windowsios-" + DateTime.Now.ToString("yyyyMMdd-HHmmss", CultureInfo.InvariantCulture);
        picker.FileTypeChoices.Add(Text("LogFileType"), new List<string> { ".log" });
        if (await picker.PickSaveFileAsync() is { } file) await Windows.Storage.FileIO.WriteTextAsync(file, LogBox.Text);
    }
    private void ResizeSurface(object sender, SizeChangedEventArgs args) => Resize();
    private void SurfaceScaleChanged(SwapChainPanel sender, object args) => Resize();
    private void Resize() => _session?.Resize(
        (int)Math.Ceiling(VmSurface.ActualWidth * VmSurface.CompositionScaleX),
        (int)Math.Ceiling(VmSurface.ActualHeight * VmSurface.CompositionScaleY),
        VmSurface.CompositionScaleX, VmSurface.CompositionScaleY);
    private void ReleaseInput(object sender, RoutedEventArgs args) => _session?.Input(3);
    private void WindowActivated(object sender, WindowActivatedEventArgs args)
    {
        if (args.WindowActivationState == WindowActivationState.Deactivated) _session?.Input(3);
    }
    private async void WindowClosed(object sender, WindowEventArgs args)
    {
        try { Configuration().Save(VmConfiguration.SettingsPath); }
        catch (Exception error) { System.Diagnostics.Debug.WriteLine(error); }
        try { await CleanupAsync(); }
        catch (Exception error) { System.Diagnostics.Debug.WriteLine(error); }
    }
    private void GuestKeyDown(object sender, KeyRoutedEventArgs args) => GuestKey(args, true);
    private void GuestKeyUp(object sender, KeyRoutedEventArgs args) => GuestKey(args, false);
    private void GuestKey(KeyRoutedEventArgs args, bool down)
    {
        uint usage = HidKeyboard.Usage((uint)args.Key, args.KeyStatus.ScanCode, args.KeyStatus.IsExtendedKey);
        if (usage == 0 || _session == null) return;
        _session.Input(1, usage, down ? 1u : 0u); args.Handled = true;
    }
    private void GuestPointerPressed(object sender, PointerRoutedEventArgs args)
    {
        DisplayInput.Focus(FocusState.Pointer); DisplayInput.CapturePointer(args.Pointer); Pointer(args);
    }
    private void GuestPointerMoved(object sender, PointerRoutedEventArgs args) => Pointer(args);
    private void GuestPointerReleased(object sender, PointerRoutedEventArgs args)
    {
        Pointer(args); DisplayInput.ReleasePointerCapture(args.Pointer);
    }
    private void GuestPointerWheel(object sender, PointerRoutedEventArgs args) => Pointer(args);
    private void GuestPointerLost(object sender, PointerRoutedEventArgs args) => _session?.Input(8);
    private void Pointer(PointerRoutedEventArgs args)
    {
        if (_session == null || _guestWidth == 0 || _guestHeight == 0) return;
        var point = args.GetCurrentPoint(VmSurface);
        double scale = Math.Min(VmSurface.ActualWidth / _guestWidth, VmSurface.ActualHeight / _guestHeight);
        if (scale <= 0) return;
        double left = (VmSurface.ActualWidth - _guestWidth * scale) / 2, top = (VmSurface.ActualHeight - _guestHeight * scale) / 2;
        uint x = (uint)Math.Clamp((point.Position.X - left) / (_guestWidth * scale) * 32767, 0, 32767);
        uint y = (uint)Math.Clamp((point.Position.Y - top) / (_guestHeight * scale) * 32767, 0, 32767);
        var p = point.Properties;
        uint buttons = (p.IsLeftButtonPressed ? 1u : 0u) | (p.IsRightButtonPressed ? 2u : 0u) | (p.IsMiddleButtonPressed ? 4u : 0u);
        _session.Input(2, x, y, buttons, unchecked((uint)Math.Clamp(p.MouseWheelDelta / 120, -127, 127)));
        args.Handled = true;
    }
}
