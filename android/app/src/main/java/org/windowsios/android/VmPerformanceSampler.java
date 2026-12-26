package org.windowsios.android;

import android.app.ActivityManager;
import android.content.Context;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Process;
import android.os.Build;
import android.os.PowerManager;
import android.os.SystemClock;
import android.util.Log;
import java.io.File;
import java.io.IOException;
import java.io.OutputStream;
import java.util.concurrent.atomic.AtomicBoolean;
import org.json.JSONArray;
import org.json.JSONObject;
import java.util.Locale;

final class VmPerformanceSampler {
    private final HandlerThread thread = new HandlerThread("VM-performance", Process.THREAD_PRIORITY_BACKGROUND);
    private final Handler handler;
    private final ActivityManager activity;
    private final PowerManager power;
    private final VmPerformanceLog log;
    private final long start = SystemClock.elapsedRealtime(), session = System.currentTimeMillis();
    private final AtomicBoolean stopped = new AtomicBoolean();
    private volatile String summary = "自动采样正在启动。";
    private volatile int phase;

    VmPerformanceSampler(Context context) throws IOException {
        log = new VmPerformanceLog(new File(context.getFilesDir(), "vm-performance"));
        activity = context.getSystemService(ActivityManager.class);
        power = context.getSystemService(PowerManager.class);
        thread.start();
        handler = new Handler(thread.getLooper());
        handler.post(sample);
    }

    private final Runnable sample = new Runnable() {
        @Override public void run() {
            if (stopped.get()) return;
            try {
                long before = SystemClock.elapsedRealtimeNanos();
                String nativeSample = VmNative.perfSample();
                ActivityManager.MemoryInfo memory = new ActivityManager.MemoryInfo();
                activity.getMemoryInfo(memory);
                int thermal = Build.VERSION.SDK_INT >= 29 ? power.getCurrentThermalStatus() : -1;
                long cost = (SystemClock.elapsedRealtimeNanos() - before) / 1000;
                log.append("session_ms=" + session + " elapsed_ms=" + (SystemClock.elapsedRealtime() - start)
                    + " phase=" + phase + " process_cpu_ms=" + Process.getElapsedCpuTime() + nativeSample
                    + " host_available_bytes=" + memory.availMem + " sampler_us=" + cost
                    + (thermal >= 0 ? " thermal=" + thermal : ""));
                summary = log.summary();
                handler.postDelayed(this, 1000);
            } catch (IOException | RuntimeException exception) {
                summary = "自动采样无法继续：" + exception.getMessage();
                Log.w("WindowsARM64", "Automatic performance capture failed", exception);
            }
        }
    };

    String summary() { return summary; }
    void export(OutputStream output) throws IOException { log.export(output); }
    void phase(int value) { if (value >= 0 && value <= 3) phase = value; }

    void guest(JSONObject value) {
        final long received = SystemClock.elapsedRealtime() - start;
        final String json = value.toString();
        handler.post(() -> {
            if (stopped.get()) return;
            try {
                StringBuilder text = new StringBuilder(String.format(Locale.ROOT,
                    "Agent %s，%d 个进程，采集 %d ms，可用内存 %.0f MiB\n",
                    value.optString("agent_version"), value.optLong("process_count"), value.optLong("collect_ms"),
                    value.optLong("available_bytes") / 1048576.0));
                JSONArray rows = value.optJSONArray("processes");
                if (rows != null) for (int i = 0; i < rows.length(); i++) {
                    JSONObject p = rows.optJSONObject(i);
                    if (p == null) continue;
                    text.append(String.format(Locale.ROOT, "%s PID=%d [%s] CPU=%s 私有=%s\n",
                        p.optString("name"), p.optLong("pid"), p.optString("arch"),
                        p.optBoolean("cpu_valid") ? String.format(Locale.ROOT, "%.1f%%/单核", p.optLong("cpu_one_core_x100") / 100.0) : "等待下一次采样",
                        p.optBoolean("memory_valid") ? String.format(Locale.ROOT, "%.1f MiB", p.optLong("private_bytes") / 1048576.0) : "不可读"));
                }
                log.guest(session, received, phase, json, text.toString());
                summary = log.summary();
            } catch (IOException error) { Log.w("WindowsARM64", "Cannot record guest telemetry", error); }
        });
    }

    void finish(Runnable completion) {
        if (!stopped.compareAndSet(false, true)) { if (completion != null) completion.run(); return; }
        handler.removeCallbacks(sample);
        handler.post(() -> {
            try { log.close(); summary = log.summary(); }
            catch (IOException exception) { Log.w("WindowsARM64", "Cannot finish performance log", exception); }
            finally { thread.quitSafely(); if (completion != null) completion.run(); }
        });
    }
}
