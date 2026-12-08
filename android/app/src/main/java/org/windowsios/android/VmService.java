package org.windowsios.android;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.os.Process;
import android.util.Log;

import java.io.File;
import java.io.IOException;
import java.io.OutputStream;
import org.json.JSONObject;

public final class VmService extends Service {
    private static final String CHANNEL = "virtual-machine";
    private static final String STOP = "org.windowsios.android.STOP_VM";
    private static volatile VmService current;
    private static boolean visible;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private Thread worker;
    private DnsRelay dnsRelay;
    private PowerManager.WakeLock wakeLock;
    private VmAudioFocus audio;
    private boolean stopping;
    private volatile boolean finished;
    private String failure;
    private boolean firmwareOnly;
    private String gpuProtocol = GpuProtocol.DEFAULT;
    private VmDisplayDebug displayDebug;
    private GuestDebugServer debugServer;
    private FusionBridge fusionBridge;
    FusionBridge fusion() { return fusionBridge; }
    private UsbPrinterSession usbPrinter;
    private VmPerformanceSampler performance;
    private boolean finishingPerformance;
    private JitCpuAffinitySession cpuAffinity;
    private final ClipboardState clipboard = new ClipboardState();
    ClipboardState clipboard() { return clipboard; }

    static VmService current() { return current; }
    static GuestDebugServer debugServer() { return current == null ? null : current.debugServer; }
    static UsbPrinterSession usbPrinter() { return current == null ? null : current.usbPrinter; }
    boolean finished() { return finished; }
    String failure() { return failure; }
    boolean firmwareOnly() { return firmwareOnly; }
    String performanceSummary() {
        String summary = performance == null ? "自动采样尚未启动。" : performance.summary();
        return summary + "\n\n" + (cpuAffinity == null ? "JIT CPU：自动选核" : cpuAffinity.status());
    }
    void exportPerformance(OutputStream output) throws IOException {
        if (performance == null) throw new IOException("自动采样尚未启动。");
        performance.export(output);
    }
    void acceptGuestTelemetry(JSONObject value) {
        if (performance != null) performance.guest(value);
    }
    void performancePhase(int phase) { if (performance != null) performance.phase(phase); }

    static void visible(boolean value) {
        visible = value;
        if (!value && current != null && current.finished) current.closeProcess();
    }

    static void stop(android.content.Context context) {
        context.startService(new Intent(context, VmService.class).setAction(STOP));
    }

    @Override public void onCreate() {
        super.onCreate();
        current = this;
        getSystemService(NotificationManager.class).createNotificationChannel(
            new NotificationChannel(CHANNEL, getString(R.string.vm_notification_channel),
                NotificationManager.IMPORTANCE_LOW));
        try {
            debugServer = new GuestDebugServer(this);
            debugServer.start();
        } catch (IOException exception) {
            Log.w("WindowsARM64", "Embedded guest debug server unavailable", exception);
        }
        fusionBridge = new FusionBridge();
        try { fusionBridge.start(); }
        catch (IOException error) {
            fusionBridge.close(); fusionBridge = null;
            Log.w("WindowsARM64", "Window fusion endpoint unavailable", error);
        }
    }

    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent != null && STOP.equals(intent.getAction())) {
            stopping = true;
            if (cpuAffinity != null) cpuAffinity.close();
            closeUsbPrinter();
            VmNative.stop();
            if (finished || worker == null) closeProcess();
            return START_NOT_STICKY;
        }
        if (worker != null || finished) return START_NOT_STICKY;
        if (intent == null || intent.getStringExtra("directory") == null) {
            stopSelf();
            return START_NOT_STICKY;
        }
        Intent launch = new Intent(this, VmActivity.class).putExtras(intent)
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
        PendingIntent open = PendingIntent.getActivity(this, 0, launch,
            PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        PendingIntent stop = PendingIntent.getService(this, 1,
            new Intent(this, VmService.class).setAction(STOP),
            PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        startForeground(1, new Notification.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_vm_notification)
            .setContentTitle(getString(R.string.vm_notification_title))
            .setContentText(getString(R.string.vm_notification_text) + " · " +
                ("venus".equals(intent.getStringExtra(GpuProtocol.EXTRA)) ? "DroidVM / Venus" : "UTM / Neptune"))
            .setContentIntent(open).setOngoing(true)
            .addAction(new Notification.Action.Builder(null, getString(R.string.stop), stop).build())
            .build());
        firmwareOnly = intent.getBooleanExtra("firmwareOnly", false);
        try { gpuProtocol = GpuProtocol.parse(intent.getStringExtra(GpuProtocol.EXTRA)); }
        catch (IllegalArgumentException exception) {
            complete(exception.getMessage());
            return START_NOT_STICKY;
        }
        displayDebug = VmDisplayDebug.attach(this, new File(intent.getStringExtra("directory")), firmwareOnly);
        if (usbPrinter == null) {
            usbPrinter = new UsbPrinterSession(this);
            usbPrinter.start();
        }
        try {
            dnsRelay = new DnsRelay(new AndroidDns(getApplicationContext()));
            VmNative.dnsPort(dnsRelay.port());
            wakeLock = getSystemService(PowerManager.class).newWakeLock(
                PowerManager.PARTIAL_WAKE_LOCK, "WindowsARM64:VM");
            wakeLock.acquire();
            try { audio = new VmAudioFocus(this); }
            catch (RuntimeException exception) { Log.w("WindowsARM64", "Audio focus unavailable", exception); }
        } catch (IOException | RuntimeException exception) {
            complete(getString(R.string.vm_service_failed, exception.getMessage()));
            return START_NOT_STICKY;
        }
        try { performance = new VmPerformanceSampler(this); }
        catch (IOException | RuntimeException exception) {
            Log.w("WindowsARM64", "Automatic performance capture unavailable", exception);
        }
        PortForwarding.restore(this);
        try {
            String cpus = CpuAffinity.normalized(intent.getStringExtra("jitCpuAffinity"));
            cpuAffinity = new JitCpuAffinitySession(new File(getApplicationInfo().nativeLibraryDir,
                "libcpu_affinity_helper.so"), cpus);
            cpuAffinity.start();
        } catch (IllegalArgumentException exception) {
            complete(exception.getMessage());
            return START_NOT_STICKY;
        }
        worker = new Thread(null, () -> {
            String result;
            try {
                result = VmNative.run(intent.getStringExtra("directory"),
                    intent.getLongExtra("memory", 4096L), intent.getIntExtra("cores", 4),
                    intent.getIntExtra("jitMiB", 512), firmwareOnly,
                    firmwareOnly ? null : LiveSnapshots.directory(this).getAbsolutePath(),
                    intent.getStringExtra("restoreSnapshot"),
                    gpuProtocol, intent.getIntExtra("guestRefreshHz", 120),
                    HardwareInfo.value(Build.MANUFACTURER, "Android"),
                    HardwareInfo.value(Build.MODEL, "Generic ARM64 Device"),
                    HardwareInfo.value(Build.BOARD, HardwareInfo.value(Build.HARDWARE, "Generic ARM64 Board")),
                    HardwareInfo.value(Build.VERSION.SDK_INT >= 31 ? Build.SOC_MODEL : null,
                        HardwareInfo.value(Build.HARDWARE, "ARM64 Processor")),
                    HardwareInfo.processorName(
                        Build.VERSION.SDK_INT >= 31 ? Build.SOC_MODEL : null,
                        Build.VERSION.SDK_INT >= 31 ? Build.SOC_MANUFACTURER : null,
                        Build.HARDWARE),
                    HardwareInfo.value(Build.VERSION.SDK_INT >= 31 ? Build.SOC_MANUFACTURER : null, "ARM"));
            } catch (RuntimeException exception) {
                result = getString(R.string.vm_service_failed, exception.getMessage());
            }
            final String error = result;
            handler.post(() -> complete(error));
        }, "Windows-vCPU", 8L << 20);
        worker.start();
        return START_NOT_STICKY;
    }

    private void complete(String error) {
        finished = true;
        failure = error;
        finishingPerformance = performance != null;
        Runnable finish = () -> {
            finishingPerformance = false;
            releaseKeepAlive();
            if (stopping || !visible) closeProcess();
        };
        if (performance != null) performance.finish(() -> handler.post(finish));
        else finish.run();
    }

    private void releaseKeepAlive() {
        if (fusionBridge != null) fusionBridge.close();
        if (cpuAffinity != null) cpuAffinity.close();
        closeUsbPrinter();
        if (audio != null) { audio.close(); audio = null; }
        if (wakeLock != null && wakeLock.isHeld()) wakeLock.release();
        VmNative.dnsPort(0);
        if (dnsRelay != null) { dnsRelay.close(); dnsRelay = null; }
        stopForeground(STOP_FOREGROUND_REMOVE);
    }

    private void closeProcess() {
        if (finishingPerformance) return;
        stopSelf();
        Process.killProcess(Process.myPid());
    }

    private void closeUsbPrinter() {
        if (usbPrinter != null) {
            usbPrinter.close();
            usbPrinter = null;
        }
    }

    @Override public void onDestroy() {
        if (performance != null) performance.finish(null);
        if (displayDebug != null) displayDebug.detach(this);
        if (debugServer != null) debugServer.stop();
        if (fusionBridge != null) fusionBridge.close();
        stopping = true;
        closeUsbPrinter();
        VmNative.stop();
        releaseKeepAlive();
        if (current == this) current = null;
        super.onDestroy();
    }

    @Override public IBinder onBind(Intent intent) { return null; }
}
