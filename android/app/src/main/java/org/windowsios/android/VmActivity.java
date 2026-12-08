package org.windowsios.android;

import android.content.ClipData;
import android.content.ClipboardManager;
import android.os.Bundle;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.content.Intent;
import android.content.res.Configuration;
import android.content.pm.PackageManager;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewConfiguration;
import android.view.WindowManager;
import android.text.InputType;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import androidx.appcompat.app.AppCompatActivity;
import androidx.appcompat.app.AlertDialog;
import com.google.android.material.button.MaterialButton;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.snackbar.Snackbar;
import com.google.android.material.tabs.TabLayout;
import com.google.android.material.textfield.TextInputEditText;
import com.google.android.material.textfield.TextInputLayout;

import org.json.JSONException;
import org.json.JSONObject;

import java.util.List;
import java.io.IOException;
import java.io.OutputStream;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.io.File;
import java.io.InputStream;
import java.io.IOException;

public final class VmActivity extends AppCompatActivity {
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final AtomicBoolean leaving = new AtomicBoolean();
    private final AtomicBoolean rendering = new AtomicBoolean(true);
    private final GuestKeys guestKeys = new GuestKeys(VmNative::key);
    private final Handler keyHandler = new Handler(Looper.getMainLooper());
    private VmKeyboardView keyboardView;
    private MaterialButton keyboardButton;
    private TabLayout screenTabs;
    private final ScreenSelection screenSelection = new ScreenSelection();
    private int selectedScreen = ScreenSelection.RAMFB;
    private boolean updatingTabs;
    private Thread drawThread;
    private boolean terminated;
    private boolean errorShown;
    private TextView status;
    private TextView moreStatus;
    private ScrollView moreActions;
    private AlertDialog moreDialog;
    private VmSurface display;
    private FrameLayout displayFrame;
    private final Runnable resizeDisplay = () -> {
        if (displayFrame == null || !inputAvailable()) return;
        int width = displayFrame.getWidth(), height = displayFrame.getHeight();
        if (width <= 0 || height <= 0) return;
        double scale = Math.min(1, 2560.0 / Math.max(width, height));
        int targetWidth = Math.max(320, (int)(width * scale) & ~7);
        int targetHeight = Math.max(200, (int)(height * scale) & ~3);
        VmNative.preferredResolution(selectedScreen, targetWidth, targetHeight);
    };
    private MaterialButton pointerModeButton;
    private MaterialButton driversButton;
    private MaterialButton pauseButton;
    private MaterialButton saveStateButton;
    private boolean pauseBusy;
    private boolean touchpadMode;
    private VmClipboard clipboardSync;
    private final Runnable update = new Runnable() {
        @Override public void run() {
            if (leaving.get()) return;
            String state = VmNative.status();
            status.setText(state);
            moreStatus.setText(state);
            VmService service = VmService.current();
            if (service != null) {
                terminated = service.finished();
                if (terminated || service.firmwareOnly()) driversButton.setEnabled(false);
                if (terminated && !errorShown && service.failure() != null && !service.failure().isEmpty()) {
                    errorShown = true;
                    new MaterialAlertDialogBuilder(VmActivity.this).setTitle(R.string.vm_stopped)
                        .setMessage(service.failure())
                        .setPositiveButton(R.string.close, (dialog, which) -> stopAndClose()).show();
                }
            }
            status.setVisibility(inputAvailable() ? View.GONE : View.VISIBLE);
            updateScreens();
            handler.removeCallbacks(resizeDisplay);
            handler.postDelayed(resizeDisplay, 350);
            keyboardView.setEnabled(inputAvailable());
            keyboardView.syncLeds(VmNative.keyboardLeds());
            long geometry = VmNative.dimensions();
            if (geometry != 0) display.resize((int)(geometry >>> 32), (int)geometry);
            updatePauseButton();
            handler.postDelayed(this, 1000);
        }
    };

    @Override public void onCreate(Bundle savedState) {
        super.onCreate(savedState);
        if (savedState != null)
            screenSelection.prefer(savedState.getInt("display_source", ScreenSelection.AUTO));
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        WindowManager.LayoutParams windowAttributes = getWindow().getAttributes();
        windowAttributes.preferredRefreshRate = FramePacer.REFRESH_RATE_HZ;
        getWindow().setAttributes(windowAttributes);
        setContentView(R.layout.activity_vm);
        SystemBars.avoid(this, findViewById(R.id.vm_root));
        LinearLayout controls = findViewById(R.id.controls);
        action(controls, R.string.vm_home, this::returnHome);
        action(controls, R.string.vm_power, this::showPower);
        keyboardButton = action(controls, R.string.keyboard, this::toggleInput);
        pointerModeButton = action(controls, R.string.touch_direct, () -> {
            display.cancelTouch();
            touchpadMode = !touchpadMode;
            pointerModeButton.setText(touchpadMode ? R.string.touch_touchpad : R.string.touch_direct);
            display.setContentDescription(getString(touchpadMode ?
                R.string.touchpad_description : R.string.desktop_description));
            if (touchpadMode) Snackbar.make(display, R.string.touchpad_help, Snackbar.LENGTH_LONG).show();
        });
        action(controls, R.string.vm_more, this::showMore);
        moreActions = new ScrollView(this);
        LinearLayout extras = new LinearLayout(this);
        extras.setOrientation(LinearLayout.VERTICAL);
        int padding = (int)(16 * getResources().getDisplayMetrics().density);
        extras.setPadding(padding, 0, padding, padding);
        moreActions.addView(extras);
        moreStatus = new TextView(this);
        moreStatus.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodySmall);
        moreStatus.setPadding(0, padding, 0, padding);
        extras.addView(moreStatus);
        driversButton = action(extras, R.string.install_drivers, () -> {
            String protocol;
            try { protocol = GpuProtocol.parse(getIntent().getStringExtra(GpuProtocol.EXTRA)); }
            catch (IllegalArgumentException exception) {
                new MaterialAlertDialogBuilder(this).setTitle(R.string.install_drivers)
                    .setMessage(exception.getMessage()).setPositiveButton(android.R.string.ok, null).show();
                return;
            }
            if ("venus".equals(protocol)) {
                new MaterialAlertDialogBuilder(this).setTitle("Venus GPU 驱动需单独提供")
                    .setMessage("当前使用 DroidVM / Venus，需要对应的 DroidVM ARM64 Windows GPU 驱动包。"
                        + "目前尚未提供经过验证的配套包，请勿安装 UTM / Neptune GPU 驱动或运行其安装脚本。\n\n"
                        + "如需其他设备驱动，可仅挂载现有只读通用驱动盘并手动选择；此操作不会安装 Venus GPU 驱动。")
                    .setNegativeButton(android.R.string.cancel, null)
                    .setPositiveButton("仅挂载其他设备驱动", (dialog, which) -> mountDrivers()).show();
                return;
            }
            mountDrivers();
        });
        action(extras, R.string.guest_debugger, this::showDebugger);
        action(extras, "性能采样", this::showPerformance);
        action(extras, R.string.ctrl_alt_del, () -> {
            if (!inputAvailable()) return;
            keyHandler.removeCallbacksAndMessages(null);
            guestKeys.release(GuestKeys.SHORTCUT);
            guestKeys.set(0xe0, GuestKeys.SHORTCUT, true);
            guestKeys.set(0xe2, GuestKeys.SHORTCUT, true);
            guestKeys.set(0x4c, GuestKeys.SHORTCUT, true);
            keyHandler.postDelayed(() -> guestKeys.release(GuestKeys.SHORTCUT), 60);
        });
        action(extras, R.string.release_keys, this::releaseKeys);
        status = findViewById(R.id.vm_status);
        screenTabs = findViewById(R.id.screen_tabs);
        screenTabs.addOnTabSelectedListener(new TabLayout.OnTabSelectedListener() {
            @Override public void onTabSelected(TabLayout.Tab tab) {
                if (updatingTabs) return;
                display.cancelTouch();
                keyboardView.releaseTouches();
                selectedScreen = (Integer)tab.getTag();
                screenSelection.prefer(selectedScreen);
                VmNative.selectScreen(selectedScreen);
                updateScreens();
                long geometry = VmNative.dimensions();
                if (geometry != 0) display.resize((int)(geometry >>> 32), (int)geometry);
                handler.removeCallbacks(resizeDisplay);
                handler.postDelayed(resizeDisplay, 350);
            }
            @Override public void onTabUnselected(TabLayout.Tab tab) {}
            @Override public void onTabReselected(TabLayout.Tab tab) {}
        });
        keyboardView = new VmKeyboardView(this, guestKeys, this::releaseKeys);
        keyboardView.setVisibility(View.GONE);
        LinearLayout content = findViewById(R.id.vm_content);
        content.addView(keyboardView, new LinearLayout.LayoutParams(-1, -2));
        resizeKeyboard();
        updateControlLayout();
        FrameLayout frame = findViewById(R.id.display_frame);
        displayFrame = frame;
        frame.addOnLayoutChangeListener((view, left, top, right, bottom, oldLeft, oldTop, oldRight, oldBottom) -> {
            if (right - left != oldRight - oldLeft || bottom - top != oldBottom - oldTop) {
                handler.removeCallbacks(resizeDisplay);
                handler.postDelayed(resizeDisplay, 350);
            }
        });
        display = new VmSurface();
        frame.addView(display, 0, new FrameLayout.LayoutParams(-1, -1, Gravity.CENTER));
        final String directory = getIntent().getStringExtra("directory");
        final boolean firmwareOnly = getIntent().getBooleanExtra("firmwareOnly", false);
        final String restore = getIntent().getStringExtra("restoreSnapshot");
        final boolean protectedSession = restore != null && !LiveSnapshots.PAUSE_SLOT.equals(restore);
        driversButton.setEnabled(!firmwareOnly && !protectedSession);
        pauseButton = action(extras, R.string.vm_pause, this::togglePause);
        pauseButton.setVisibility(firmwareOnly ? View.GONE : View.VISIBLE);
        saveStateButton = action(extras, R.string.vm_save_state, () -> saveMemoryState(false));
        saveStateButton.setVisibility(firmwareOnly ? View.GONE : View.VISIBLE);
        clipboardSync = new VmClipboard(this);
        MaterialButton clipboardButton = action(extras, clipboardSync.enabled() ? "剪贴板：开" : "剪贴板：关", () -> {});
        clipboardButton.setOnClickListener(view -> {
            clipboardSync.enabled(!clipboardSync.enabled());
            clipboardButton.setText(clipboardSync.enabled() ? "剪贴板：开" : "剪贴板：关");
        });
        action(extras, R.string.port_forwarding, () -> {
            if (keyboardView.getVisibility() == View.VISIBLE) toggleInput();
            PortForwarding.show(this);
        });
        action(extras, R.string.usb_printer, () -> {
            if (keyboardView.getVisibility() == View.VISIBLE) toggleInput();
            showUsbPrinter();
        });
        if (protectedSession || firmwareOnly) {
            TextView mode = new TextView(this);
            mode.setText(protectedSession ? R.string.live_snapshot_mode : R.string.vm_uefi_subtitle);
            extras.addView(mode, 0);
        }
        if (directory == null) {
            finish();
            return;
        }
        VmService.visible(true);
        try {
            startForegroundService(new Intent(this, VmService.class).putExtras(getIntent()));
            if (Build.VERSION.SDK_INT >= 33 &&
                checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED)
                requestPermissions(new String[]{android.Manifest.permission.POST_NOTIFICATIONS}, 20);
        } catch (RuntimeException exception) {
            terminated = true;
            new MaterialAlertDialogBuilder(this).setTitle(R.string.error_title)
                .setMessage(getString(R.string.vm_service_failed, exception.getMessage()))
                .setPositiveButton(R.string.close, (dialog, which) -> finish()).show();
        }
    }

    private void updatePauseButton() {
        int state = VmNative.pauseState();
        pauseButton.setEnabled(!terminated && !pauseBusy && !leaving.get());
        saveStateButton.setEnabled(!terminated && !pauseBusy && !leaving.get() && state != 2);
        if (!pauseBusy)
            pauseButton.setText(state == 0 ? R.string.vm_pause : R.string.vm_continue);
    }

    private void togglePause() {
        if (pauseBusy || terminated || leaving.get()) return;
        boolean pause = VmNative.pauseState() == 0;
        releaseKeys();
        display.cancelTouch();
        pauseBusy = true;
        updatePauseButton();
        new Thread(() -> {
            String result = VmNative.setPaused(pause);
            handler.post(() -> {
                pauseBusy = false;
                if (isFinishing() || isDestroyed()) return;
                updatePauseButton();
                if (result != null && !result.isEmpty())
                    new MaterialAlertDialogBuilder(this).setMessage(result)
                        .setPositiveButton(R.string.ok, null).show();
            });
        }, "VM-pause").start();
    }

    private void saveMemoryState(boolean exitAfterSave) {
        if (pauseBusy || terminated || leaving.get()) return;
        if (VmNative.pauseState() == 2) {
            if (exitAfterSave) stopAndClose();
            return;
        }
        releaseKeys();
        display.cancelTouch();
        pauseBusy = true;
        updatePauseButton();
        new Thread(() -> {
            VmStateSave result = VmStateSave.capture(VmNative::pauseState, VmNative::saveState);
            handler.post(() -> {
                pauseBusy = false;
                if (isFinishing() || isDestroyed()) return;
                updatePauseButton();
                if (result.saved()) {
                    if (exitAfterSave) stopAndClose();
                    else Snackbar.make(display, R.string.vm_state_saved, Snackbar.LENGTH_LONG).show();
                } else {
                    String message = getString(result.state == 1 ?
                        R.string.vm_save_failed_suspended : R.string.vm_save_failed);
                    if (result.error != null && !result.error.isEmpty()) message += "\n\n" + result.error;
                    new MaterialAlertDialogBuilder(this).setTitle(R.string.vm_save_failed_title)
                        .setMessage(message).setPositiveButton(R.string.ok, null).show();
                }
            });
        }, "VM-save-state").start();
    }

    @Override protected void onStart() {
        super.onStart();
        if (clipboardSync != null) clipboardSync.start();
        VmDisplayDebug.show(display);
        VmService.visible(true);
        rendering.set(true);
        drawThread = new Thread(() -> {
            Process.setThreadPriority(Process.THREAD_PRIORITY_DISPLAY);
            FramePacer pacer = new FramePacer(System.nanoTime());
            while (rendering.get()) {
                boolean idle = VmNative.draw();
                try {
                    long delay = pacer.delay(System.nanoTime());
                    if (delay > 0) Thread.sleep(delay / 1_000_000, (int)(delay % 1_000_000));
                    if (idle && rendering.get()) {
                        VmNative.waitForFrame();
                        pacer.reset(System.nanoTime());
                    }
                } catch (InterruptedException exception) {
                    break;
                }
            }
        }, "Windows-display");
        drawThread.start();
        handler.post(update);
    }

    private void mountDrivers() {
        if (leaving.get() || terminated) return;
        driversButton.setEnabled(false);
        driversButton.setText(R.string.mounting_drivers);
        new Thread(() -> {
            String error;
            try (InputStream source = getAssets().open("drivers/virtio_win.iso")) {
                File image = DriverMedia.prepare(source, new File(getFilesDir(), "drivers"));
                error = VmNative.mountDrivers(image.getAbsolutePath());
            } catch (IOException exception) {
                error = exception.getMessage();
                if (error == null) error = getString(R.string.drivers_failed);
            }
            final String result = error;
            handler.post(() -> {
                if (leaving.get() || terminated) return;
                driversButton.setText(result == null ? R.string.drivers_mounted : R.string.install_drivers);
                driversButton.setEnabled(result != null);
                new MaterialAlertDialogBuilder(this).setTitle(R.string.install_drivers)
                    .setMessage(result == null ? getString(R.string.drivers_help) : result)
                    .setPositiveButton(android.R.string.ok, null).show();
            });
        }, "ARM64-driver-media").start();
    }

    private boolean inputAvailable() {
        return !leaving.get() && !terminated && !pauseBusy && VmNative.inputReady();
    }

    private void showDebugger() {
        if (keyboardView.getVisibility() == View.VISIBLE) toggleInput();
        GuestDebugServer server = VmService.debugServer();
        if (server == null) {
            Snackbar.make(display, R.string.guest_debugger_unavailable, Snackbar.LENGTH_LONG).show();
            return;
        }
        int padding = (int)(20 * getResources().getDisplayMetrics().density);
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        content.setPadding(padding, padding / 2, padding, 0);

        TextView status = new TextView(this);
        status.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodySmall);
        status.setTextIsSelectable(true);
        content.addView(status);

        TextView route = new TextView(this);
        route.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodySmall);
        route.setPadding(0, padding / 2, 0, padding / 2);
        route.setTextIsSelectable(true);
        content.addView(route);

        TextInputLayout commandField = new TextInputLayout(this);
        commandField.setHint(getString(R.string.guest_debugger_command));
        commandField.setBoxBackgroundMode(TextInputLayout.BOX_BACKGROUND_OUTLINE);
        commandField.setHintAnimationEnabled(true);
        TextInputEditText command = new TextInputEditText(commandField.getContext());
        command.setMinLines(2);
        command.setMaxLines(5);
        command.setSingleLine(false);
        command.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        command.setTypeface(android.graphics.Typeface.MONOSPACE);
        command.setText("winver");
        commandField.addView(command);
        content.addView(commandField);

        LinearLayout actions = new LinearLayout(this);
        actions.setOrientation(LinearLayout.HORIZONTAL);
        HorizontalScrollView actionScroll = new HorizontalScrollView(this);
        actionScroll.setHorizontalScrollBarEnabled(false);
        actionScroll.addView(actions);
        content.addView(actionScroll);

        TextView result = new TextView(this);
        result.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodySmall);
        result.setTextIsSelectable(true);
        result.setPadding(0, padding / 2, 0, 0);
        ScrollView resultScroll = new ScrollView(this);
        int resultHeight = (int)(180 * getResources().getDisplayMetrics().density);
        resultScroll.addView(result, new ScrollView.LayoutParams(-1, -2));
        content.addView(resultScroll, new LinearLayout.LayoutParams(-1, resultHeight));

        MaterialAlertDialogBuilder builder = new MaterialAlertDialogBuilder(this)
            .setTitle(R.string.guest_debugger)
            .setView(content)
            .setNegativeButton(R.string.close, null);
        androidx.appcompat.app.AlertDialog dialog = builder.create();

        Runnable refresh = () -> {
            try {
                JSONObject state = server.status();
                String client = state.optString("client", "未连接");
                boolean online = state.optBoolean("online", false);
                status.setText(getString(online ? R.string.guest_debugger_online :
                    R.string.guest_debugger_offline, client));
            } catch (IOException exception) {
                status.setText(getString(R.string.guest_debugger_error, exception.getMessage()));
            }
            List<String> addresses = server.lanBaseUrls();
            route.setText(getString(R.string.guest_debugger_routes,
                server.guestBase(), addresses.isEmpty() ? "未发现局域网 IPv4" : addresses.get(0)));
        };
        refresh.run();

        debugAction(actions, getString(R.string.guest_debugger_launch),
            () -> queueDebug(server, "launch", command, result));
        debugAction(actions, getString(R.string.guest_debugger_interactive),
            () -> queueDebug(server, "interactive", command, result));
        debugAction(actions, getString(R.string.guest_debugger_powershell),
            () -> queueDebug(server, "powershell", command, result));
        debugAction(actions, getString(R.string.guest_debugger_cmd),
            () -> queueDebug(server, "cmd", command, result));
        debugAction(actions, getString(R.string.guest_debugger_update),
            () -> queueDebug(server, "update", command, result));
        debugAction(actions, getString(R.string.guest_debugger_refresh), refresh);
        debugAction(actions, getString(R.string.guest_debugger_bootstrap), () -> {
            copy(server.bootstrapCommand());
            Toast.makeText(this, R.string.guest_debugger_bootstrap_copied, Toast.LENGTH_SHORT).show();
        });
        debugAction(actions, getString(R.string.guest_debugger_native), () -> {
            copy(server.nativeBootstrapCommand());
            Toast.makeText(this, R.string.guest_debugger_native_copied, Toast.LENGTH_SHORT).show();
        });
        debugAction(actions, getString(R.string.guest_debugger_example), () -> {
            List<String> addresses = server.lanBaseUrls();
            String base = addresses.isEmpty() ? "http://手机IP:8769" : addresses.get(0);
            copy("Invoke-RestMethod -Method Post -Uri " + base + "/queue " +
                "-Headers @{Authorization='Bearer " + server.token() + "'} " +
                "-ContentType 'application/json; charset=utf-8' " +
                "-Body '{\"shell\":\"cmd\",\"command\":\"whoami\",\"timeout_seconds\":30}'");
            Toast.makeText(this, R.string.guest_debugger_example_copied, Toast.LENGTH_SHORT).show();
        });
        Runnable statusPoll = new Runnable() {
            @Override public void run() { refresh.run(); handler.postDelayed(this, 1000); }
        };
        dialog.setOnDismissListener(ignored -> handler.removeCallbacks(statusPoll));
        dialog.show();
        handler.post(statusPoll);
    }

    private void showPerformance() {
        TextView text = new TextView(this);
        int padding = (int)(20 * getResources().getDisplayMetrics().density);
        text.setPadding(padding, padding / 2, padding, padding / 2);
        text.setTextIsSelectable(true);
        ScrollView scroll = new ScrollView(this);
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        MaterialButton mark = new MaterialButton(this);
        mark.setText("标记当前测试阶段");
        mark.setOnClickListener(view -> new MaterialAlertDialogBuilder(this).setTitle("标记测试阶段")
            .setItems(new String[]{"未标记/结束测试", "CPU-Z 单核", "CPU-Z 多核", "桌面/打开程序"}, (which, phase) -> {
                VmService service = VmService.current();
                if (service != null) service.performancePhase(phase);
            }).show());
        content.addView(mark);
        content.addView(text);
        scroll.addView(content);
        Runnable refresh = new Runnable() {
            @Override public void run() {
                VmService service = VmService.current();
                text.setText(service == null ? "虚拟机服务未运行。" : service.performanceSummary());
                handler.postDelayed(this, 1000);
            }
        };
        androidx.appcompat.app.AlertDialog dialog = new MaterialAlertDialogBuilder(this)
            .setTitle("自动性能采样").setView(scroll).setNegativeButton(R.string.close, null)
            .setNeutralButton("复制摘要", (which, button) -> copy(text.getText().toString()))
            .setPositiveButton("导出报告", (which, button) -> {
                Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                    .setType("text/plain").putExtra(Intent.EXTRA_TITLE, "vm-performance.txt");
                startActivityForResult(intent, 71);
            }).create();
        dialog.setOnDismissListener(ignored -> handler.removeCallbacks(refresh));
        dialog.show();
        refresh.run();
    }

    private void showUsbPrinter() {
        int padding = (int)(20 * getResources().getDisplayMetrics().density);
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        content.setPadding(padding, padding / 2, padding, 0);

        TextView usbStatus = new TextView(this);
        usbStatus.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodyLarge);
        usbStatus.setTextIsSelectable(true);
        content.addView(usbStatus);

        TextView help = new TextView(this);
        help.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodySmall);
        help.setPadding(0, padding / 2, 0, padding / 2);
        help.setText(R.string.usb_printer_help);
        help.setTextIsSelectable(true);
        content.addView(help);

        Runnable refresh = () -> {
            UsbPrinterSession session = VmService.usbPrinter();
            usbStatus.setText(session == null ? "USB 服务尚未启动。请等待虚拟机服务就绪后重试。" : session.status());
        };
        androidx.appcompat.app.AlertDialog dialog = new MaterialAlertDialogBuilder(this)
            .setTitle(R.string.usb_printer)
            .setView(content)
            .setNegativeButton(R.string.close, null)
            .setPositiveButton(R.string.usb_printer_rescan, (which, button) -> {
                UsbPrinterSession session = VmService.usbPrinter();
                if (session != null) session.refresh(true);
                refresh.run();
            })
            .create();
        Runnable poll = new Runnable() {
            @Override public void run() {
                refresh.run();
                if (dialog.isShowing()) handler.postDelayed(this, 700);
            }
        };
        dialog.setOnDismissListener(ignored -> handler.removeCallbacks(poll));
        dialog.show();
        refresh.run();
        handler.post(poll);
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != 71 || result != RESULT_OK || data == null || data.getData() == null) return;
        VmService service = VmService.current();
        if (service == null) return;
        new Thread(() -> {
            String message = "性能报告已导出。";
            try (OutputStream output = getContentResolver().openOutputStream(data.getData())) {
                if (output == null) throw new IOException("无法打开导出文件。");
                service.exportPerformance(output);
            } catch (IOException | RuntimeException exception) { message = "导出失败：" + exception.getMessage(); }
            final String notice = message;
            runOnUiThread(() -> {
                if (!isFinishing() && !isDestroyed()) Toast.makeText(this, notice, Toast.LENGTH_LONG).show();
            });
        }, "VM-performance-export").start();
    }

    private MaterialButton debugAction(LinearLayout parent, String label, Runnable action) {
        MaterialButton button = new MaterialButton(this, null,
            com.google.android.material.R.attr.materialButtonOutlinedStyle);
        button.setText(label);
        button.setOnClickListener(view -> action.run());
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(-2, -2);
        params.setMarginEnd((int)(8 * getResources().getDisplayMetrics().density));
        parent.addView(button, params);
        return button;
    }

    private void queueDebug(GuestDebugServer server, String shell, TextInputEditText command,
                            TextView result) {
        String text = command.getText() == null ? "" : command.getText().toString();
        try {
            String chosen = GuestDebugCommand.shell(shell, text);
            String id = server.queue(chosen, text, 120);
            result.setText(getString(R.string.guest_debugger_queued, id));
            AtomicInteger attempts = new AtomicInteger(360);
            Runnable[] poll = new Runnable[1];
            poll[0] = () -> {
                try {
                    JSONObject value = server.result(id);
                    if (value != null) {
                        StringBuilder output = new StringBuilder();
                        output.append(getString(R.string.guest_debugger_exit,
                            value.optInt("exit_code"), value.optBoolean("timed_out"))).append('\n');
                        String stdout = value.optString("stdout", "");
                        String stderr = value.optString("stderr", "");
                        if (chosen.equals("launch") && value.optInt("exit_code") == 0)
                            output.append("已投递到当前用户桌面；返回成功表示进程已启动。\n");
                        if (!stdout.isEmpty()) output.append(stdout);
                        if (!stderr.isEmpty()) {
                            if (output.length() > 0) output.append('\n');
                            output.append(stderr);
                        }
                        result.setText(output.toString());
                        return;
                    }
                    JSONObject state = server.status();
                    String progress = id.equals(state.optString("task_id")) ?
                        "Windows agent 已接收，正在执行（" + chosen + "）。" :
                        state.optBoolean("online") ? "正在等待前面的任务或 Agent 更新完成。" : "正在等待 Windows agent 连接。";
                    result.setText(progress + "\n任务：" + id);
                } catch (IOException exception) {
                    result.setText(getString(R.string.guest_debugger_error, exception.getMessage()));
                    return;
                }
                if (attempts.decrementAndGet() > 0) handler.postDelayed(poll[0], 500);
                else result.setText(R.string.guest_debugger_timeout);
            };
            handler.postDelayed(poll[0], 500);
        } catch (IOException | IllegalArgumentException exception) {
            result.setText(getString(R.string.guest_debugger_error, exception.getMessage()));
        }
    }

    @SuppressWarnings("deprecation")
    private void copy(String value) {
        ClipboardManager clipboard = (ClipboardManager)getSystemService(CLIPBOARD_SERVICE);
        clipboard.setPrimaryClip(ClipData.newPlainText("WindowsiOS debug", value));
    }

    private void releaseKeys() {
        keyHandler.removeCallbacksAndMessages(null);
        if (keyboardView != null) keyboardView.reset();
        guestKeys.release(GuestKeys.HARDWARE | GuestKeys.SCREEN | GuestKeys.SHORTCUT);
        VmNative.releaseKeys();
    }

    private void toggleInput() {
        boolean show = keyboardView.getVisibility() != View.VISIBLE;
        releaseKeys();
        keyboardView.setVisibility(show ? View.VISIBLE : View.GONE);
        keyboardButton.setText(show ? R.string.hide_keyboard : R.string.keyboard);
        display.requestFocus();
    }

    private void resizeKeyboard() {
        int height = getResources().getDisplayMetrics().heightPixels;
        int maxHeight = (int)(height * 0.46f);
        int fullHeight = (int)(324 * getResources().getDisplayMetrics().density);
        keyboardView.getLayoutParams().height = Math.min(maxHeight, fullHeight);
        keyboardView.requestLayout();
    }

    @Override public void onConfigurationChanged(Configuration configuration) {
        super.onConfigurationChanged(configuration);
        releaseKeys();
        if (display != null) display.cancelTouch();
        resizeKeyboard();
        updateControlLayout();
    }

    private void updateControlLayout() {
        boolean landscape = getResources().getConfiguration().orientation == Configuration.ORIENTATION_LANDSCAPE;
        LinearLayout root = findViewById(R.id.vm_root);
        root.setLayoutDirection(View.LAYOUT_DIRECTION_LTR);
        root.setOrientation(landscape ? LinearLayout.HORIZONTAL : LinearLayout.VERTICAL);
        View content = findViewById(R.id.vm_content);
        content.setLayoutParams(new LinearLayout.LayoutParams(landscape ? 0 : -1, landscape ? -1 : 0, 1));
        VmControlBar bar = findViewById(R.id.vm_control_bar);
        bar.setLayoutParams(new LinearLayout.LayoutParams(landscape ? -2 : -1, landscape ? -1 : -2));
        bar.setRail(landscape);
    }

    private void returnHome() {
        releaseKeys();
        display.cancelTouch();
        startActivity(new Intent(this, MainActivity.class)
            .addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP | Intent.FLAG_ACTIVITY_SINGLE_TOP));
        finish();
    }

    private void showPower() {
        releaseKeys();
        display.cancelTouch();
        new MaterialAlertDialogBuilder(this).setTitle(R.string.vm_power)
            .setItems(new CharSequence[]{getString(R.string.shut_down), getString(R.string.stop)}, (dialog, which) -> {
                if (which == 0) VmNative.power();
                else confirmStop();
            }).setNegativeButton(R.string.cancel, null).show();
    }

    private void showMore() {
        if (moreDialog != null && moreDialog.isShowing()) return;
        if (keyboardView.getVisibility() == View.VISIBLE) toggleInput();
        releaseKeys();
        display.cancelTouch();
        moreStatus.setText(VmNative.status());
        if (moreActions.getParent() != null) ((ViewGroup)moreActions.getParent()).removeView(moreActions);
        moreDialog = new MaterialAlertDialogBuilder(this).setTitle(R.string.vm_more)
            .setView(moreActions).setPositiveButton(R.string.close, null).create();
        moreDialog.show();
    }

    private void updateScreens() {
        int[] screens = VmNative.screens();
        if (screens == null) return;
        if (screens.length == 0 && screenTabs.getTabCount() > 0 && !VmNative.inputReady()) return;
        if (screens.length == 0) screens = new int[]{ScreenSelection.RAMFB, 1024, 768};
        screenTabs.setVisibility(screens.length > 3 ? View.VISIBLE : View.GONE);
        int resolved = screenSelection.resolve(screens);
        if (resolved != selectedScreen) {
            selectedScreen = resolved;
            display.cancelTouch();
        }
        VmNative.selectScreen(selectedScreen);
        boolean changed = screenTabs.getTabCount() != screens.length / 3;
        for (int i = 0; !changed && i + 2 < screens.length; i += 3)
            changed = !Integer.valueOf(screens[i]).equals(screenTabs.getTabAt(i / 3).getTag());
        updatingTabs = true;
        if (changed) {
            screenTabs.removeAllTabs();
            for (int i = 0; i + 2 < screens.length; i += 3)
                screenTabs.addTab(screenTabs.newTab().setTag(screens[i]), false);
        }
        for (int i = 0; i + 2 < screens.length; i += 3) {
            TabLayout.Tab tab = screenTabs.getTabAt(i / 3);
            String name = screens[i] == ScreenSelection.RAMFB ? getString(R.string.screen_ramfb) :
                getString(R.string.screen_number, screens[i] + 1);
            tab.setText(name);
            tab.setContentDescription(getString(R.string.screen_description, name, screens[i + 1], screens[i + 2]));
            if (screens[i] == selectedScreen) tab.select();
        }
        updatingTabs = false;
    }

    private MaterialButton action(LinearLayout parent, int label, Runnable action) {
        return action(parent, getString(label), action);
    }

    private MaterialButton action(LinearLayout parent, CharSequence label, Runnable action) {
        MaterialButton button = new MaterialButton(this, null,
            com.google.android.material.R.attr.materialButtonOutlinedStyle);
        button.setText(label);
        button.setLayoutDirection(View.LAYOUT_DIRECTION_LTR);
        boolean extra = parent.getOrientation() == LinearLayout.VERTICAL;
        button.setOnClickListener(view -> {
            if (extra && moreDialog != null) moreDialog.dismiss();
            action.run();
        });
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(extra ? -1 : -2, -2);
        if (!extra) {
            float density = getResources().getDisplayMetrics().density;
            button.setMinWidth((int)(48 * density));
            button.setPaddingRelative((int)(12 * density), button.getPaddingTop(),
                (int)(12 * density), button.getPaddingBottom());
            params.setMarginEnd((int)(4 * density));
        }
        parent.addView(button, params);
        return button;
    }

    private void confirmStop() {
        if (pauseBusy) {
            Snackbar.make(display, R.string.vm_pause_wait, Snackbar.LENGTH_LONG).show();
            return;
        }
        int state = VmNative.pauseState();
        MaterialAlertDialogBuilder dialog = new MaterialAlertDialogBuilder(this).setTitle(R.string.stop_title)
            .setMessage(state == 2 ? R.string.vm_stop_saved_pause : state == 1 ? R.string.vm_stop_ram_pause : R.string.stop_message)
            .setNegativeButton(R.string.cancel, null)
            .setPositiveButton(state == 2 ? R.string.vm_exit_saved : R.string.stop, (which, button) -> stopAndClose());
        VmService service = VmService.current();
        if (!terminated && service != null && !service.firmwareOnly() && state != 2)
            dialog.setNeutralButton(R.string.vm_save_exit, (which, button) -> saveMemoryState(true));
        dialog.show();
    }

    private void stopAndClose() {
        if (!leaving.compareAndSet(false, true)) return;
        display.cancelTouch();
        releaseKeys();
        handler.removeCallbacks(update);
        handler.removeCallbacks(resizeDisplay);
        status.setText(R.string.flushing_disks);
        status.setVisibility(View.VISIBLE);
        VmService.stop(this);
    }

    @Override public void onBackPressed() {
        if (keyboardView.getVisibility() == View.VISIBLE) toggleInput();
        else confirmStop();
    }

    @Override protected void onStop() {
        if (clipboardSync != null) clipboardSync.stop();
        VmDisplayDebug.hide(display);
        rendering.set(false);
        if (drawThread != null) drawThread.interrupt();
        handler.removeCallbacks(update);
        handler.removeCallbacks(resizeDisplay);
        if (display != null) display.cancelTouch();
        releaseKeys();
        VmService.visible(false);
        super.onStop();
    }

    @Override protected void onSaveInstanceState(Bundle state) {
        state.putInt("display_source", screenSelection.preference());
        super.onSaveInstanceState(state);
    }

    @Override protected void onDestroy() {
        if (moreDialog != null) moreDialog.dismiss();
        if (clipboardSync != null) clipboardSync.stop();
        rendering.set(false);
        if (drawThread != null) drawThread.interrupt();
        if (display != null) display.cancelTouch();
        handler.removeCallbacks(update);
        handler.removeCallbacks(resizeDisplay);
        releaseKeys();
        VmNative.surface(null);
        super.onDestroy();
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        View focus = getCurrentFocus();
        if (!getWindow().getDecorView().hasWindowFocus() || focus != null && focus.onCheckIsTextEditor())
            return super.dispatchKeyEvent(event);
        if (event.getKeyCode() == KeyEvent.KEYCODE_BACK && display != null && display.mouseBack(event))
            return true;
        int usage = usage(event.getKeyCode());
        if (usage == 0 || event.getAction() == KeyEvent.ACTION_MULTIPLE)
            return super.dispatchKeyEvent(event);
        if (event.getAction() == KeyEvent.ACTION_UP) {
            guestKeys.set(usage, GuestKeys.HARDWARE, false);
        } else if (inputAvailable()) {
            guestKeys.set(usage, GuestKeys.HARDWARE, true);
        }
        if (keyboardView != null) keyboardView.refresh();
        return true;
    }

    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (clipboardSync != null) clipboardSync.focus(focused);
        if (!focused) {
            if (display != null) display.cancelTouch();
            releaseKeys();
        }
    }

    private static int usage(int keyCode) {
        if (keyCode >= KeyEvent.KEYCODE_A && keyCode <= KeyEvent.KEYCODE_Z)
            return 4 + keyCode - KeyEvent.KEYCODE_A;
        if (keyCode >= KeyEvent.KEYCODE_1 && keyCode <= KeyEvent.KEYCODE_9)
            return 0x1e + keyCode - KeyEvent.KEYCODE_1;
        if (keyCode >= KeyEvent.KEYCODE_F1 && keyCode <= KeyEvent.KEYCODE_F12)
            return 0x3a + keyCode - KeyEvent.KEYCODE_F1;
        switch (keyCode) {
            case KeyEvent.KEYCODE_0: return 0x27;
            case KeyEvent.KEYCODE_ENTER: return 0x28;
            case KeyEvent.KEYCODE_ESCAPE: return 0x29;
            case KeyEvent.KEYCODE_DEL: return 0x2a;
            case KeyEvent.KEYCODE_TAB: return 0x2b;
            case KeyEvent.KEYCODE_SPACE: return 0x2c;
            case KeyEvent.KEYCODE_MINUS: return 0x2d;
            case KeyEvent.KEYCODE_EQUALS: return 0x2e;
            case KeyEvent.KEYCODE_LEFT_BRACKET: return 0x2f;
            case KeyEvent.KEYCODE_RIGHT_BRACKET: return 0x30;
            case KeyEvent.KEYCODE_BACKSLASH: return 0x31;
            case KeyEvent.KEYCODE_SEMICOLON: return 0x33;
            case KeyEvent.KEYCODE_APOSTROPHE: return 0x34;
            case KeyEvent.KEYCODE_GRAVE: return 0x35;
            case KeyEvent.KEYCODE_COMMA: return 0x36;
            case KeyEvent.KEYCODE_PERIOD: return 0x37;
            case KeyEvent.KEYCODE_SLASH: return 0x38;
            case KeyEvent.KEYCODE_CAPS_LOCK: return 0x39;
            case KeyEvent.KEYCODE_INSERT: return 0x49;
            case KeyEvent.KEYCODE_MOVE_HOME: return 0x4a;
            case KeyEvent.KEYCODE_PAGE_UP: return 0x4b;
            case KeyEvent.KEYCODE_FORWARD_DEL: return 0x4c;
            case KeyEvent.KEYCODE_MOVE_END: return 0x4d;
            case KeyEvent.KEYCODE_PAGE_DOWN: return 0x4e;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return 0x4f;
            case KeyEvent.KEYCODE_DPAD_LEFT: return 0x50;
            case KeyEvent.KEYCODE_DPAD_DOWN: return 0x51;
            case KeyEvent.KEYCODE_DPAD_UP: return 0x52;
            case KeyEvent.KEYCODE_CTRL_LEFT: return 0xe0;
            case KeyEvent.KEYCODE_SHIFT_LEFT: return 0xe1;
            case KeyEvent.KEYCODE_ALT_LEFT: return 0xe2;
            case KeyEvent.KEYCODE_META_LEFT: return 0xe3;
            case KeyEvent.KEYCODE_CTRL_RIGHT: return 0xe4;
            case KeyEvent.KEYCODE_SHIFT_RIGHT: return 0xe5;
            case KeyEvent.KEYCODE_ALT_RIGHT: return 0xe6;
            case KeyEvent.KEYCODE_META_RIGHT: return 0xe7;
            default: return 0;
        }
    }

    private final class VmSurface extends SurfaceView implements SurfaceHolder.Callback {
        private int guestWidth = 1024;
        private int guestHeight = 768;
        private final int[] touchIds = new int[5], touchX = new int[5], touchY = new int[5];
        private final Touchpad touchpad;
        private int mouseButtons;
        private boolean mouseOver, mouseBackDown;
        private final Runnable releaseClick = new Runnable() {
            @Override public void run() {
                sendPointer(touchpad.heldButtons(), 0);
            }
        };
        private final Runnable holdTouchpadButton = new Runnable() {
            @Override public void run() {
                if (touchpad.startDrag()) sendPointer(touchpad.heldButtons(), 0);
            }
        };

        VmSurface() {
            super(VmActivity.this);
            ViewConfiguration gestures = ViewConfiguration.get(VmActivity.this);
            touchpad = new Touchpad(gestures.getScaledTouchSlop(),
                40 * getResources().getDisplayMetrics().density, ViewConfiguration.getLongPressTimeout(),
                ViewConfiguration.getDoubleTapTimeout(), gestures.getScaledDoubleTapSlop());
            setContentDescription(getString(R.string.desktop_description));
            setFocusable(true);
            setFocusableInTouchMode(true);
            getHolder().addCallback(this);
        }

        void resize(int width, int height) {
            if (guestWidth != width || guestHeight != height) {
                guestWidth = width;
                guestHeight = height;
                requestLayout();
            }
        }

        @Override protected void onMeasure(int widthSpec, int heightSpec) {
            int width = MeasureSpec.getSize(widthSpec);
            int height = MeasureSpec.getSize(heightSpec);
            if ((long)width * guestHeight > (long)height * guestWidth) {
                width = height * guestWidth / guestHeight;
            } else {
                height = width * guestHeight / guestWidth;
            }
            setMeasuredDimension(width, height);
        }

        @Override public void surfaceCreated(SurfaceHolder holder) {
            if (rendering.get()) VmDisplayDebug.show(this);
            requestFrameRate(holder);
            VmNative.surface(holder.getSurface());
        }

        @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
            if (rendering.get()) VmDisplayDebug.show(this);
            requestFrameRate(holder);
            VmNative.surface(holder.getSurface());
        }

        private void requestFrameRate(SurfaceHolder holder) {
            if (Build.VERSION.SDK_INT >= 30)
                holder.getSurface().setFrameRate(FramePacer.REFRESH_RATE_HZ,
                    android.view.Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE);
        }

        @Override public void surfaceDestroyed(SurfaceHolder holder) {
            VmDisplayDebug.hide(this);
            cancelTouch();
            VmNative.surface(null);
        }

        @Override public boolean onTouchEvent(MotionEvent event) {
            if (getWidth() == 0 || getHeight() == 0) return true;
            if (touchpadMode && !isMouse(event)) return touchpadEvent(event);
            if (!isMouse(event)) {
                if (event.getActionMasked() == MotionEvent.ACTION_DOWN) {
                    handler.removeCallbacks(releaseClick);
                    requestFocus();
                    if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(true);
                }
                sendTouchscreen(event);
                if (event.getActionMasked() == MotionEvent.ACTION_UP ||
                    event.getActionMasked() == MotionEvent.ACTION_CANCEL)
                    if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(false);
                if (event.getActionMasked() == MotionEvent.ACTION_UP) performClick();
                return true;
            }
            int action = event.getActionMasked();
            if (action == MotionEvent.ACTION_DOWN) {
                handler.removeCallbacks(releaseClick);
                requestFocus();
            }
            sendMouse(event, 0);
            if (action == MotionEvent.ACTION_UP) performClick();
            return true;
        }

        private boolean isMouse(MotionEvent event) {
            return event.isFromSource(InputDevice.SOURCE_MOUSE) ||
                event.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE;
        }

        private void sendMouse(MotionEvent event, int wheel) {
            int action = event.getActionMasked();
            int changed = action == MotionEvent.ACTION_BUTTON_PRESS || action == MotionEvent.ACTION_BUTTON_RELEASE
                ? event.getActionButton() : 0;
            if (action == MotionEvent.ACTION_CANCEL) mouseBackDown = false;
            mouseButtons = MouseButtons.fromMotion(action, event.getButtonState(), changed);
            mouseOver = action != MotionEvent.ACTION_HOVER_EXIT && action != MotionEvent.ACTION_CANCEL &&
                event.getX() >= 0 && event.getX() < getWidth() && event.getY() >= 0 && event.getY() < getHeight();
            touchpad.cursorX = Math.max(0, Math.min(1, event.getX() / getWidth()));
            touchpad.cursorY = Math.max(0, Math.min(1, event.getY() / getHeight()));
            sendPointer(touchpad.heldButtons(), wheel);
        }

        private void sendPointer(int touchButtons, int wheel) {
            VmNative.pointer(touchpad.cursorX, touchpad.cursorY,
                MouseButtons.withBack(mouseButtons, mouseBackDown) | touchButtons, wheel);
        }

        boolean mouseBack(KeyEvent event) {
            if (!event.isFromSource(InputDevice.SOURCE_MOUSE) && event.getScanCode() != 0x111)
                return false;
            int action = event.getAction();
            if (action == KeyEvent.ACTION_DOWN && mouseOver && !leaving.get()) {
                if (mouseBackDown) return true;
                handler.removeCallbacks(releaseClick);
                mouseBackDown = true;
            } else if (action == KeyEvent.ACTION_UP && mouseBackDown) {
                mouseBackDown = false;
            } else {
                return false;
            }
            sendPointer(touchpad.heldButtons(), 0);
            return true;
        }

        private void sendTouchscreen(MotionEvent event) {
            int action = event.getActionMasked();
            int excluded = action == MotionEvent.ACTION_POINTER_UP ? event.getActionIndex()
                : action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL ? 0 : -1;
            int count = action == MotionEvent.ACTION_CANCEL || action == MotionEvent.ACTION_UP
                ? 0 : event.getPointerCount() - (excluded >= 0 ? 1 : 0);
            count = Math.max(0, Math.min(5, count));
            for (int source = 0, target = 0; source < event.getPointerCount() && target < count; source++) {
                if (source == excluded) continue;
                touchIds[target] = event.getPointerId(source);
                touchX[target] = Math.max(0, Math.min(32767, Math.round(event.getX(source) * 32767f / getWidth())));
                touchY[target] = Math.max(0, Math.min(32767, Math.round(event.getY(source) * 32767f / getHeight())));
                target++;
            }
            VmNative.multitouch(touchIds, touchX, touchY, count);
        }

        void cancelTouch() {
            handler.removeCallbacks(releaseClick);
            handler.removeCallbacks(holdTouchpadButton);
            touchpad.cancel();
            mouseButtons = 0;
            mouseBackDown = false;
            mouseOver = false;
            VmNative.multitouch(null, null, null, 0);
            VmNative.pointer(touchpad.cursorX, touchpad.cursorY, 0, 0);
        }

        private boolean touchpadEvent(MotionEvent event) {
            int action = event.getActionMasked();
            if (action == MotionEvent.ACTION_CANCEL) {
                cancelTouch();
                return true;
            }
            int excluded = action == MotionEvent.ACTION_POINTER_UP ? event.getActionIndex() : -1;
            int count = event.getPointerCount() - (excluded >= 0 ? 1 : 0);
            float centerX = 0, centerY = 0;
            for (int index = 0; index < event.getPointerCount(); index++) {
                if (index == excluded) continue;
                centerX += event.getX(index);
                centerY += event.getY(index);
            }
            centerX /= count;
            centerY /= count;
            float span = count == 2 ? (float)Math.hypot(event.getX(0) - event.getX(1),
                event.getY(0) - event.getY(1)) : 0;
            if (action == MotionEvent.ACTION_DOWN) {
                handler.removeCallbacks(releaseClick);
                // A fast second tap can arrive before the first tap's delayed release.
                sendPointer(0, 0);
                requestFocus();
                handler.removeCallbacks(holdTouchpadButton);
                if (touchpad.begin(centerX, centerY, event.getEventTime()))
                    handler.postAtTime(holdTouchpadButton, event.getEventTime() + ViewConfiguration.getTapTimeout());
            } else if (action == MotionEvent.ACTION_POINTER_DOWN || action == MotionEvent.ACTION_POINTER_UP) {
                handler.removeCallbacks(holdTouchpadButton);
                int previousButtons = touchpad.heldButtons();
                touchpad.changeFingers(count, centerX, centerY, span);
                if (previousButtons != touchpad.heldButtons()) sendPointer(touchpad.heldButtons(), 0);
            } else if (action == MotionEvent.ACTION_MOVE) {
                if (touchpad.startDragOnMove(centerX, centerY)) {
                    handler.removeCallbacks(holdTouchpadButton);
                    sendPointer(touchpad.heldButtons(), 0);
                }
                int wheel = touchpad.move(centerX, centerY, span, getWidth(), getHeight());
                sendPointer(touchpad.heldButtons(), wheel);
            } else if (action == MotionEvent.ACTION_UP) {
                handler.removeCallbacks(holdTouchpadButton);
                touchpad.move(centerX, centerY, span, getWidth(), getHeight());
                if (touchpad.heldButtons() != 0) sendPointer(touchpad.heldButtons(), 0);
                int buttons = touchpad.end(event.getEventTime());
                sendPointer(0, 0);
                if (buttons != 0) {
                    sendPointer(buttons, 0);
                    handler.postDelayed(releaseClick, 45);
                    performClick();
                }
            }
            return true;
        }

        @Override public boolean onGenericMotionEvent(MotionEvent event) {
            if (!isMouse(event) || getWidth() == 0 || getHeight() == 0)
                return super.onGenericMotionEvent(event);
            int action = event.getActionMasked();
            if (action == MotionEvent.ACTION_BUTTON_PRESS) {
                handler.removeCallbacks(releaseClick);
                requestFocus();
            }
            int wheel = action == MotionEvent.ACTION_SCROLL
                ? (int)Math.max(-127, Math.min(127, event.getAxisValue(MotionEvent.AXIS_VSCROLL))) : 0;
            sendMouse(event, wheel);
            return true;
        }

        @Override public boolean onHoverEvent(MotionEvent event) {
            if (!isMouse(event) || getWidth() == 0 || getHeight() == 0) return super.onHoverEvent(event);
            sendMouse(event, 0);
            return true;
        }

        @Override public boolean performClick() {
            super.performClick();
            return true;
        }
    }
}
