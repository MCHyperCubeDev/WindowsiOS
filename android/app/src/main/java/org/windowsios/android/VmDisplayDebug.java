package org.windowsios.android;

import android.app.ActivityManager;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ApplicationInfo;
import android.graphics.Bitmap;
import android.graphics.Rect;
import android.os.Build;
import android.os.Debug;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.PowerManager;
import android.os.Process;
import android.os.SystemClock;
import android.util.Log;
import android.view.PixelCopy;
import android.view.Surface;
import android.view.SurfaceView;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Locale;
import java.util.zip.Deflater;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

final class VmDisplayDebug extends BroadcastReceiver {
    private static final String ACTION = "org.windowsios.android.CAPTURE_VM_DISPLAY";
    private static final int SAMPLE_MS = 200;
    private static final long RETENTION_MS = 30 * 60 * 1000L;
    private static volatile Display display;
    private final HandlerThread thread = new HandlerThread("VM-display-debug");
    private final Handler handler;
    private final File directory;
    private final boolean firmwareOnly;
    private boolean capturing, detached;

    private static final class Display {
        final SurfaceView view;
        final Surface surface;
        final int width, height;

        Display(SurfaceView view) {
            this.view = view;
            surface = view.getHolder().getSurface();
            Rect bounds = view.getHolder().getSurfaceFrame();
            width = bounds.width();
            height = bounds.height();
        }
    }

    private VmDisplayDebug(File directory, boolean firmwareOnly) {
        this.directory = directory;
        this.firmwareOnly = firmwareOnly;
        thread.start();
        handler = new Handler(thread.getLooper());
    }

    static VmDisplayDebug attach(Context context, File directory, boolean firmwareOnly) {
        if ((context.getApplicationInfo().flags & ApplicationInfo.FLAG_DEBUGGABLE) == 0)
            return null;
        VmDisplayDebug receiver = new VmDisplayDebug(directory, firmwareOnly);
        IntentFilter filter = new IntentFilter(ACTION);
        try {
            if (Build.VERSION.SDK_INT >= 33)
                context.registerReceiver(receiver, filter, "android.permission.DUMP", receiver.handler,
                    Context.RECEIVER_EXPORTED);
            else
                context.registerReceiver(receiver, filter, "android.permission.DUMP", receiver.handler);
            return receiver;
        } catch (RuntimeException exception) {
            receiver.thread.quitSafely();
            Log.e("VmDisplayDebug", "Cannot register the diagnostic receiver", exception);
            return null;
        }
    }

    void detach(Context context) {
        context.unregisterReceiver(this);
        handler.post(() -> {
            detached = true;
            if (!capturing) thread.quitSafely();
        });
    }

    static void show(SurfaceView view) {
        display = new Display(view);
    }

    static void hide(SurfaceView view) {
        Display current = display;
        if (current != null && current.view == view) display = null;
    }

    @Override public void onReceive(Context context, Intent intent) {
        if (!ACTION.equals(intent.getAction())) return;
        String token = intent.getStringExtra("token");
        int seconds = intent.getIntExtra("seconds", -2);
        int perf = intent.getIntExtra("perf", 0);
        boolean trace = intent.getBooleanExtra("gpu_trace", false);
        boolean outputs = intent.getBooleanExtra("outputs", false);
        Display target = display;
        if (token == null || !token.matches("[0-9a-f]{32}") || seconds < -1 || seconds > 15 ||
                perf < 0 || perf > 60 || (perf > 0 && seconds != -1) ||
                (trace && perf == 0) || (outputs && (seconds != 0 || perf > 0))) {
            setResultData("invalid capture request");
        } else if (capturing || detached) {
            setResultData("capture already running");
        } else {
            int limit = seconds == 0 ? 2560 : 960;
            int sourceWidth = target == null ? 0 : target.width;
            int sourceHeight = target == null ? 0 : target.height;
            int longest = Math.max(limit, Math.max(sourceWidth, sourceHeight));
            int width = Math.max(1, (int)((long)sourceWidth * limit / longest));
            int height = Math.max(1, (int)((long)sourceHeight * limit / longest));
            File cache = context.getCacheDir();
            capturing = true;
            handler.post(() -> {
                try {
                    Capture capture = new Capture(target, cache, token, seconds, width, height, outputs);
                    if (perf > 0) capture.startPerformance(perf * 1000L, trace,
                        context.getSystemService(ActivityManager.class), context.getSystemService(PowerManager.class));
                    else if (outputs) capture.captureOutputs();
                    else if (seconds < 0) capture.finish("backend status only");
                    else if (sourceWidth == 0 || sourceHeight == 0) capture.finish("no visible surface");
                    else capture.sample();
                } catch (IOException | RuntimeException exception) {
                    Log.e("VmDisplayDebug", "Cannot start capture", exception);
                    idle();
                }
            });
            setResultData(trace ? "started gpu trace" : outputs ? "started outputs" : "started");
        }
    }

    private void idle() {
        capturing = false;
        if (detached) thread.quitSafely();
    }

    private final class Capture {
        private final Display target;
        private final File temporary, output;
        private final ZipOutputStream archive;
        private final Bitmap bitmap;
        private final long start;
        private final long duration;
        private final String initialState;
        private final boolean outputs;
        private final StringBuilder samples = new StringBuilder("elapsed_ms\tfile\tpixelcopy\n");
        private final StringBuilder sources = new StringBuilder("source\telapsed_ms\twidth\theight\tstate\tfile\n");
        private File traceFile;
        private FileOutputStream traceStream;
        private boolean tracing;
        private long traceStart;
        private long surfaceRequested;
        private int frames;
        private boolean finished, inFlight;
        private final Runnable timeout = () -> finish("PixelCopy did not return");

        Capture(Display target, File cache, String token, int seconds, int width, int height,
                boolean outputs) throws IOException {
            this.target = target;
            this.outputs = outputs;
            duration = seconds * 1000L;
            temporary = new File(cache, "vm-display-" + token + ".partial");
            output = new File(cache, "vm-display-" + token + ".zip");
            File[] previous = cache.listFiles((folder, name) ->
                name.matches("vm-display-[0-9a-f]{32}\\.(zip|tsv|partial)"));
            if (previous != null) for (File file : previous)
                if (System.currentTimeMillis() - file.lastModified() > RETENTION_MS) file.delete();
            initialState = VmNative.debugState();
            bitmap = seconds < 0 || (outputs && target == null) ? null :
                Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
            try {
                archive = new ZipOutputStream(new FileOutputStream(temporary));
            } catch (IOException exception) {
                if (bitmap != null) bitmap.recycle();
                throw exception;
            }
            archive.setLevel(Deflater.NO_COMPRESSION);
            start = SystemClock.uptimeMillis();
        }

        void startPerformance(long window, boolean trace, ActivityManager activity, PowerManager power) {
            try {
                if (trace) {
                    traceFile = new File(output.getParentFile(), output.getName().replace(".zip", ".tsv"));
                    traceStream = new FileOutputStream(traceFile);
                    traceStream.write("elapsed_us\tevent\targ1\targ2\targ3\targ4\targ5\targ6\n"
                        .getBytes(StandardCharsets.US_ASCII));
                    traceStart = SystemClock.uptimeMillis() - start;
                    tracing = VmNative.gpuTraceStart();
                    if (!tracing) throw new IOException("GPU trace already running");
                }
                performance(window, new StringBuilder(), activity, power);
            } catch (IOException | RuntimeException exception) {
                Log.e("VmDisplayDebug", "Cannot start performance capture", exception);
                finish("performance start failed");
            }
        }

        private void drainTrace(boolean stop) throws IOException {
            if (!tracing) return;
            if (stop) tracing = false;
            String rows = VmNative.gpuTraceRead(stop);
            if (rows == null) throw new IOException("GPU trace buffer unavailable");
            traceStream.write(rows.getBytes(StandardCharsets.US_ASCII));
        }

        void performance(long window, StringBuilder rows, ActivityManager activity, PowerManager power) {
            long elapsed = SystemClock.uptimeMillis() - start;
            boolean done = elapsed >= window || detached;
            try {
                rows.append("elapsed_ms=").append(elapsed).append(" process_cpu_ms=").append(Process.getElapsedCpuTime())
                    .append(VmNative.perfSample());
                ActivityManager.MemoryInfo memory = new ActivityManager.MemoryInfo();
                activity.getMemoryInfo(memory);
                rows.append(" host_available_bytes=").append(memory.availMem);
                if (rows.indexOf(" pss_kib=") < 0 || elapsed >= window)
                    rows.append(" pss_kib=").append(Debug.getPss());
                if (Build.VERSION.SDK_INT >= 29) rows.append(" thermal=").append(power.getCurrentThermalStatus());
                rows.append('\n');
                drainTrace(done);
            } catch (IOException | RuntimeException exception) {
                Log.e("VmDisplayDebug", "Cannot sample VM performance", exception);
                finish("performance sample failed");
                return;
            }
            if (done) {
                try {
                    writeText("performance.txt", rows.toString());
                    finish(detached ? "performance interrupted" : "performance captured");
                } catch (IOException exception) {
                    finish("performance write failed");
                }
            } else {
                handler.postAtTime(() -> performance(window, rows, activity, power),
                    start + Math.min(window, (elapsed / 1000L + 1) * 1000L));
            }
        }

        private void addOutput(String name, long elapsed, Bitmap frame, String state) throws IOException {
            String file = "";
            if (frame != null) {
                file = name + ".png";
                archive.putNextEntry(new ZipEntry(file));
                if (!frame.compress(Bitmap.CompressFormat.PNG, 100, archive))
                    throw new IOException("PNG encoding failed for " + name);
                archive.closeEntry();
            }
            outputRow(name, elapsed, frame == null ? 0 : frame.getWidth(),
                frame == null ? 0 : frame.getHeight(), state, file);
        }

        private void outputRow(String name, long elapsed, int width, int height, String state, String file) {
            sources.append(name).append('\t').append(elapsed).append('\t')
                .append(width).append('\t').append(height).append('\t')
                .append(state).append('\t').append(file).append('\n');
        }

        void captureOutputs() {
            long elapsed = SystemClock.uptimeMillis() - start;
            try {
                int[][] images = VmNative.videoOutputs();
                String surfaceFailure = requestSurface();
                String[] names = {"ramfb", "virtio-scanout-0", "virtio-pending-0"};
                for (int index = 0; index < images.length; index++) {
                    int[] image = images[index];
                    String name = index < names.length ? names[index] : image[2] == 6 ?
                        "virtio-candidates" : "virtio-resource-" + Integer.toUnsignedString(image[3]);
                    if (image == null) {
                        addOutput(name, elapsed, null, "unavailable");
                        continue;
                    }
                    if (image.length == 4) {
                        String state = image[2] == 4 ? "no_backing" : image[2] == 5 ?
                            "backing_unavailable" : "limit_reached";
                        outputRow(name, elapsed, image[0], image[1], state, "");
                        continue;
                    }
                    Bitmap frame = Bitmap.createBitmap(image, 4, image[0], image[0], image[1],
                        Bitmap.Config.ARGB_8888);
                    try {
                        String state = image[2] == 1 ? "active" : image[2] == 0 ? "configured" :
                            image[2] == 3 ? "candidate" : index == 2 ? "pending" : "waiting_for_flush";
                        addOutput(name, elapsed, frame, state);
                    } finally {
                        frame.recycle();
                    }
                }
                if (surfaceFailure != null) finish("outputs captured; " + surfaceFailure);
            } catch (IOException | RuntimeException exception) {
                Log.e("VmDisplayDebug", "Cannot capture VM outputs", exception);
                finish("output capture failed");
            }
        }

        void sample() {
            String failure = requestSurface();
            if (failure != null) finish(failure);
        }

        private String requestSurface() {
            if (target == null || display != target || target.surface == null || !target.surface.isValid())
                return "surface closed or changed";
            try {
                surfaceRequested = SystemClock.uptimeMillis() - start;
                PixelCopy.request(target.surface, bitmap, this::copied, handler);
                inFlight = true;
                handler.postDelayed(timeout, 3000);
                return null;
            } catch (RuntimeException exception) {
                return "surface unavailable";
            }
        }

        private void copied(int result) {
            inFlight = false;
            handler.removeCallbacks(timeout);
            if (finished) {
                bitmap.recycle();
                return;
            }
            long elapsed = SystemClock.uptimeMillis() - start;
            String name = "";
            try {
                if (outputs) {
                    addOutput("android-surface", surfaceRequested, result == PixelCopy.SUCCESS ? bitmap : null,
                        result == PixelCopy.SUCCESS ? "presented" : "pixelcopy_" + result);
                    finish("outputs captured");
                    return;
                }
                if (result == PixelCopy.SUCCESS) {
                    name = String.format(Locale.ROOT, "frame-%04d.png", frames++);
                    archive.putNextEntry(new ZipEntry(name));
                    if (!bitmap.compress(Bitmap.CompressFormat.PNG, 100, archive))
                        throw new IOException("PNG encoding failed");
                    archive.closeEntry();
                }
                samples.append(elapsed).append('\t').append(name).append('\t').append(result).append('\n');
            } catch (IOException | RuntimeException exception) {
                finish("capture write failed: " + exception.getMessage());
                return;
            }
            if (duration == 0 || SystemClock.uptimeMillis() - start + SAMPLE_MS >= duration)
                finish("finished");
            else
                handler.postDelayed(this::sample, SAMPLE_MS);
        }

        private void finish(String reason) {
            if (finished) return;
            finished = true;
            handler.removeCallbacks(timeout);
            try {
                try (ZipOutputStream stream = archive) {
                    if (tracing) drainTrace(true);
                    if (traceStream != null) {
                        traceStream.close();
                        archive.putNextEntry(new ZipEntry("gpu-events.tsv"));
                        Files.copy(traceFile.toPath(), archive);
                        archive.closeEntry();
                        writeText("gpu-trace-start-ms.txt", Long.toString(traceStart));
                    }
                    if (outputs) {
                        if (sources.indexOf("\nandroid-surface\t") < 0)
                            addOutput("android-surface", SystemClock.uptimeMillis() - start, null, "unavailable");
                        writeText("outputs.tsv", sources.toString());
                    }
                    writeText("samples.tsv", samples.toString());
                    writeText("duration-ms.txt", Long.toString(Math.max(0L,
                        Math.min(duration, reason.equals("finished") ? duration : SystemClock.uptimeMillis() - start))));
                    writeText("status.txt", reason + "\n" + VmNative.status() + "\n");
                    writeText("backend-before.txt", initialState);
                    writeText("backend-after.txt", VmNative.debugState());
                    logTail(firmwareOnly ? "uefi-debug.log" : "vm-debug.log");
                    logTail(firmwareOnly ? "uefi-serial.log" : "serial.log");
                }
                if (!temporary.renameTo(output)) throw new IOException("Cannot publish capture");
            } catch (IOException | RuntimeException exception) {
                temporary.delete();
                Log.e("VmDisplayDebug", "Cannot save capture", exception);
            } finally {
                if (tracing) {
                    tracing = false;
                    VmNative.gpuTraceRead(true);
                }
                if (traceStream != null) {
                    try { traceStream.close(); } catch (IOException ignored) {}
                    traceFile.delete();
                }
                if (bitmap != null && !inFlight) bitmap.recycle();
                idle();
            }
        }

        private void writeText(String name, String value) throws IOException {
            archive.putNextEntry(new ZipEntry(name));
            archive.write(value.getBytes(StandardCharsets.UTF_8));
            archive.closeEntry();
        }

        private void logTail(String name) throws IOException {
            byte[] data;
            try (RandomAccessFile log = new RandomAccessFile(new File(directory, name), "r")) {
                long length = log.length();
                data = new byte[(int)Math.min(length, 256 * 1024)];
                log.seek(length - data.length);
                log.readFully(data);
            } catch (IOException exception) {
                writeText(name + ".missing.txt", "Log could not be read\n");
                return;
            }
            archive.putNextEntry(new ZipEntry(name));
            archive.write(data);
            archive.closeEntry();
        }
    }
}
