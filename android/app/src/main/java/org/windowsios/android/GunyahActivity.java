package org.windowsios.android;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.Uri;
import android.os.Bundle;
import android.os.PowerManager;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.atomic.AtomicBoolean;
import org.json.JSONObject;

/** Separate experimental process/firmware/disk. No JIT fallback and no module installation. */
public final class GunyahActivity extends Activity {
    private static final int IMPORT_RUNTIME = 701, IMPORT_DISK = 702;
    private final AtomicBoolean busy = new AtomicBoolean(), stopping = new AtomicBoolean();
    private final AtomicBoolean closing = new AtomicBoolean(), logPending = new AtomicBoolean();
    private final Object lifecycle = new Object();
    private final AtomicBoolean supervisorStarted = new AtomicBoolean(), supervisorExited = new AtomicBoolean();
    private volatile Process process;
    private volatile java.net.Socket displaySocket;
    private volatile RfbClient client;
    private File base, runtime, disk, runDirectory;
    private int vncPort;
    private String vncPassword;
    private TextView status;
    private Screen screen;
    private PowerManager.WakeLock wake;
    private final StringBuilder log = new StringBuilder();
    private final java.util.concurrent.ThreadPoolExecutor inputs = new java.util.concurrent.ThreadPoolExecutor(
        1, 1, 0, java.util.concurrent.TimeUnit.MILLISECONDS, new java.util.concurrent.LinkedBlockingQueue<Runnable>());

    @Override public void onCreate(Bundle saved) {
        super.onCreate(saved);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        File privateFiles;
        try { privateFiles = getFilesDir().getCanonicalFile(); }
        catch (IOException error) { finish(); return; }
        base = new File(privateFiles, "gunyah");
        runtime = new File(base, "runtime-crosvm-v2");
        disk = new File(base, GunyahCrosvmConfig.BASE_DISK_NAME);
        base.mkdirs();
        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        status = new TextView(this);
        status.setText("Gunyah / crosvm 实验后端 · 不修改内核\n需要匹配保护模式 DMA 驱动的独立 Windows 磁盘。默认临时写入，退出丢弃更改。\n原 JIT 系统盘不会被使用。切到后台会停止此实验 VM。");
        layout.addView(status);
        button(layout, "导入经校验的用户态运行时 ZIP", () -> choose(IMPORT_RUNTIME));
        button(layout, "导入独立 Windows Gunyah 磁盘副本", () -> choose(IMPORT_DISK));
        button(layout, "启动 crosvm / Gunyah（1 核 / 1024 MiB / 临时写入）", this::start);
        button(layout, "发送关机请求", () -> new Thread(() -> {
            try { command("Powerbtn"); } catch (Exception error) { append("关机请求：" + error.getMessage()); }
        }, "Gunyah-power").start());
        button(layout, "停止", this::stop);
        screen = new Screen();
        layout.addView(screen, new LinearLayout.LayoutParams(-1, 0, 1));
        setContentView(layout);
    }

    private void button(LinearLayout parent, String label, Runnable action) {
        Button button = new Button(this); button.setText(label);
        button.setOnClickListener(view -> action.run()); parent.addView(button);
    }
    private void choose(int request) {
        if (busy.get() || closing.get()) { append("先等待当前操作和 VMM 清理结束。"); return; }
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT).setType("application/octet-stream")
            .addCategory(Intent.CATEGORY_OPENABLE);
        startActivityForResult(intent, request);
    }
    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null || data.getData() == null || !busy.compareAndSet(false, true)) return;
        stopping.set(false);
        Uri uri = data.getData();
        new Thread(() -> {
            try {
                if (request == IMPORT_RUNTIME) {
                    Map<String, String> expected = new HashMap<>();
                    StringBuilder text = new StringBuilder();
                    try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                            getAssets().open("gunyah-runtime-manifest.json"), StandardCharsets.UTF_8))) {
                        String line; while ((line = reader.readLine()) != null) text.append(line);
                    }
                    JSONObject manifest = new JSONObject(text.toString());
                    if (!"crosvm".equals(manifest.optString("backend")) || manifest.optInt("layout") != 2)
                        throw new IOException("运行时清单不是 crosvm v2。");
                    JSONObject files = manifest.getJSONObject("files");
                    java.util.Iterator<String> names = files.keys();
                    while (names.hasNext()) { String name = names.next(); expected.put(name, files.getString(name)); }
                    try (InputStream input = getContentResolver().openInputStream(uri)) {
                        if (input == null) throw new IOException("运行时文档不可读。");
                        InputStream cancelable = new java.io.FilterInputStream(input) {
                            private void check() throws IOException {
                                if (stopping.get() || isFinishing() || isDestroyed()) throw new IOException("运行时导入已取消。");
                            }
                            @Override public int read() throws IOException { check(); return in.read(); }
                            @Override public int read(byte[] bytes, int offset, int length) throws IOException {
                                check(); return in.read(bytes, offset, length);
                            }
                            @Override public void close() throws IOException { super.close(); check(); }
                        };
                        GunyahRuntimeInstaller.install(cancelable, runtime, expected);
                    }
                    append("用户态运行时已校验导入；未包含内核模块。兼容性仍需启动验证。");
                } else if (request == IMPORT_DISK) {
                    if (disk.exists()) throw new IOException("独立磁盘已存在，请先通过文件管理备份/移除后重试。");
                    File temporary = new File(base, "import.tmp");
                    if (temporary.exists()) throw new IOException("上次导入临时文件仍存在，请先检查。");
                    boolean installed = false;
                    try {
                        try (InputStream input = getContentResolver().openInputStream(uri);
                                FileOutputStream output = new FileOutputStream(temporary)) {
                            if (input == null) throw new IOException("磁盘文档不可读。");
                            byte[] buffer = new byte[65536]; int count; long bytes = 0;
                            while ((count = input.read(buffer)) != -1) {
                                if (isFinishing() || stopping.get()) throw new IOException("导入已取消。");
                                bytes += count;
                                if (bytes > (128L << 30)) throw new IOException("磁盘副本超过 128 GiB。");
                                output.write(buffer, 0, count);
                            }
                            if (bytes < 512) throw new IOException("磁盘副本过小。");
                            output.getFD().sync();
                        }
                        if (disk.exists() || !temporary.renameTo(disk)) throw new IOException("磁盘副本发布失败。");
                        installed = true;
                    } finally { if (!installed) temporary.delete(); }
                    append("独立磁盘副本已导入。启动默认使用临时写入。");
                }
            } catch (Exception error) { append("导入结束：" + error.getMessage()); }
            finally { busy.set(false); }
        }, "Gunyah-import").start();
    }

    private void start() {
        if (busy.get() || closing.get()) { append("当前操作或旧 VMM 仍在清理。"); return; }
        new AlertDialog.Builder(this).setTitle("Gunyah 实验启动")
            .setMessage("仅使用用户态 VMM 与现有 /dev/gunyah。不会安装模块、修改内核或回退 JIT。\n"
                + "固件与 Windows 保护模式驱动匹配尚待设备验证，SM8650 原厂内核仍可能启动失败。\n"
                + "默认临时写入；退出或切到后台停止。继续后系统将请求 Root。")
            .setNegativeButton("取消", null).setPositiveButton("启动", (dialog, which) -> launch()).show();
    }
    private void launch() {
        if (closing.get() || !busy.compareAndSet(false, true)) return;
        stopping.set(false);
        supervisorStarted.set(false); supervisorExited.set(false);
        new Thread(() -> {
            try {
                GunyahCrosvmConfig.validateArtifacts(runtime, disk);
                File helper = new File(getApplicationInfo().nativeLibraryDir, "libgunyah_launch.so");
                if (!helper.isFile()) throw new IOException("未部署 Root VMM 监督器。");
                runDirectory = new File(base, "r" + Long.toHexString(System.nanoTime()));
                if (!runDirectory.mkdir()) throw new IOException("创建独立运行目录失败。");
                runDirectory.setReadable(false, false); runDirectory.setExecutable(false, false);
                runDirectory.setWritable(false, false); runDirectory.setReadable(true, true);
                runDirectory.setExecutable(true, true); runDirectory.setWritable(true, true);
                android.system.Os.chmod(runDirectory.getAbsolutePath(), 0700);
                File overlay = new File(runDirectory, "disk.qcow2");
                GunyahDiskOverlay.create(disk, overlay);
                try (java.net.ServerSocket reservation = new java.net.ServerSocket()) {
                    reservation.bind(new java.net.InetSocketAddress("127.0.0.1", 0));
                    vncPort = reservation.getLocalPort();
                }
                byte[] random = new byte[6]; new java.security.SecureRandom().nextBytes(random);
                vncPassword = android.util.Base64.encodeToString(random,
                    android.util.Base64.NO_WRAP | android.util.Base64.URL_SAFE);
                List<String> argv = GunyahCrosvmConfig.build(runtime, overlay, runDirectory, 1024, 1,
                    vncPort, vncPassword);
                // Sockets are reachable only through the application-owned 0700
                // run directory. Allow the app UID to connect to root-owned sockets.
                StringBuilder shell = new StringBuilder("umask 000; exec env ");
                shell.append(RootGunyah.shellQuote("TMPDIR=" + runDirectory.getAbsolutePath())).append(' ');
                for (Map.Entry<String, String> entry : GunyahCrosvmConfig.environment(runtime).entrySet())
                    shell.append(RootGunyah.shellQuote(entry.getKey() + "=" + entry.getValue())).append(' ');
                shell.append(RootGunyah.shellQuote(helper.getAbsolutePath())).append(" -- ");
                for (String arg : argv) shell.append(RootGunyah.shellQuote(arg)).append(' ');
                Process created = new ProcessBuilder("su", "-c", shell.toString()).start();
                synchronized (lifecycle) {
                    process = created;
                    if (stopping.get()) throw new IOException("启动已取消。");
                    created.getOutputStream().write('G'); created.getOutputStream().flush();
                }
                drain(created.getInputStream(), "stdout"); drain(created.getErrorStream(), "stderr");
                if (stopping.get()) throw new IOException("启动已取消。");
                PowerManager power = getSystemService(PowerManager.class);
                wake = power.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "WindowsARM64:Gunyah");
                wake.acquire(30L * 60 * 1000);
                append("已请求 Root crosvm / Gunyah 进程，等待显示；此消息不表示 Windows 已启动。");
                connectDisplay();
            } catch (Exception error) { if (!stopping.get()) append("启动/显示结束：" + error.getMessage()); }
            finally {
                stop();
                if (!closing.get()) cleanupRunDirectory(runDirectory);
                busy.set(false);
            }
        }, "Gunyah-VMM").start();
    }

    private void connectDisplay() throws Exception {
        long deadline = System.nanoTime() + 45_000_000_000L;
        while (!stopping.get()) {
            Process current = process;
            if (current == null || !current.isAlive()) throw new IOException("VMM 已退出，请检查下方日志。");
            java.net.Socket socket = new java.net.Socket();
            try {
                socket.connect(new java.net.InetSocketAddress("127.0.0.1", vncPort), 1000);
                socket.setTcpNoDelay(true);
                RfbClient connected = new RfbClient(socket.getInputStream(), socket.getOutputStream(),
                    screen::frame, vncPassword);
                synchronized (lifecycle) {
                    if (stopping.get()) { socket.close(); return; }
                    displaySocket = socket; client = connected;
                }
                connected.run(); return;
            } catch (IOException error) {
                socket.close();
                if (client != null || System.nanoTime() >= deadline) throw error;
                Thread.sleep(100);
            }
        }
    }
    private void drain(InputStream input, String name) {
        new Thread(() -> {
            byte[] bytes = new byte[1024]; int count;
            StringBuilder markers = new StringBuilder();
            try { while ((count = input.read(bytes)) >= 0) {
                String text = new String(bytes, 0, count, StandardCharsets.UTF_8);
                markers.append(text);
                if (markers.indexOf("WIGUNYAH-LAUNCH 1 START ") >= 0) supervisorStarted.set(true);
                if (markers.indexOf("WIGUNYAH-LAUNCH 1 EXIT ") >= 0) supervisorExited.set(true);
                if (markers.length() > 256) markers.delete(0, markers.length() - 256);
                append(name + ": " + text);
            } } catch (IOException ignored) { }
        }, "Gunyah-" + name).start();
    }
    private void append(String text) {
        synchronized (log) { log.append(text).append('\n'); if (log.length() > 12000) log.delete(0, log.length() - 12000); }
        if (logPending.compareAndSet(false, true)) status.postDelayed(() -> {
            synchronized (log) { if (!isDestroyed()) status.setText(log.toString()); }
            logPending.set(false);
        }, 100);
    }
    private void command(String name) throws Exception {
        if (runDirectory == null) throw new IOException("尚未启动。");
        try (LocalSocket socket = new LocalSocket(LocalSocket.SOCKET_SEQPACKET)) {
            socket.connect(new LocalSocketAddress(new File(runDirectory, "control.sock").getPath(),
                LocalSocketAddress.Namespace.FILESYSTEM));
            socket.setSoTimeout(2000);
            socket.getOutputStream().write(CrosvmControlProtocol.request(name));
            byte[] packet = new byte[4097];
            int count = socket.getInputStream().read(packet);
            CrosvmControlProtocol.checkResponse(packet, count);
        }
    }
    private void stop() {
        stopping.set(true);
        java.net.Socket socket;
        RfbClient display;
        Process current;
        synchronized (lifecycle) {
            socket = displaySocket; displaySocket = null;
            display = client; client = null;
            current = process; process = null;
            if (current != null) closing.set(true);
        }
        if (socket != null) try { socket.close(); } catch (IOException ignored) { }
        if (display != null) display.close();
        if (current != null) {
            final File stoppedDirectory = runDirectory;
            try { current.getOutputStream().close(); } catch (IOException ignored) { }
            new Thread(() -> {
                try {
                    if (!current.waitFor(4, java.util.concurrent.TimeUnit.SECONDS))
                        append("正在等待 Root 监督器清理，暂不允许再次启动。");
                    // Keep the launch gate closed while this actual su/helper process
                    // is still running; killing only the su client is not a VM stop.
                    current.waitFor();
                    long deadline = System.nanoTime() + 20_000_000_000L;
                    while (supervisorStarted.get() && !supervisorExited.get() && System.nanoTime() < deadline)
                        Thread.sleep(100);
                    if (supervisorStarted.get() && !supervisorExited.get()) {
                        append("未收到监督器退出确认；此页面保持启动锁定，请检查 Root 日志。");
                        return;
                    }
                    cleanupRunDirectory(stoppedDirectory);
                    closing.set(false);
                    append("Root 进程已退出，已执行临时文件回收检查。");
                } catch (InterruptedException interrupted) { Thread.currentThread().interrupt(); }
            }, "Gunyah-stop").start();
        }
        PowerManager.WakeLock held = wake; wake = null; if (held != null && held.isHeld()) held.release();
    }
    private void cleanupRunDirectory(File directory) {
        if (directory == null) return;
        try {
            // Only this session's generated child is eligible; never follow a
            // substituted link or cross into the runtime/base-image directories.
            if (!directory.getName().matches("r[0-9a-f]+") ||
                !directory.getParentFile().getCanonicalFile().equals(base.getCanonicalFile()) ||
                !directory.getCanonicalFile().equals(directory.getAbsoluteFile()))
                throw new IOException("临时目录路径已变化，停止回收。");
            java.nio.file.Path root = directory.toPath();
            if (!java.nio.file.Files.exists(root, java.nio.file.LinkOption.NOFOLLOW_LINKS)) return;
            java.nio.file.Files.walkFileTree(root, new java.nio.file.SimpleFileVisitor<java.nio.file.Path>() {
                @Override public java.nio.file.FileVisitResult visitFile(java.nio.file.Path path,
                        java.nio.file.attribute.BasicFileAttributes attributes) throws IOException {
                    java.nio.file.Files.delete(path); return java.nio.file.FileVisitResult.CONTINUE;
                }
                @Override public java.nio.file.FileVisitResult postVisitDirectory(java.nio.file.Path path,
                        IOException error) throws IOException {
                    if (error != null) throw error;
                    java.nio.file.Files.delete(path); return java.nio.file.FileVisitResult.CONTINUE;
                }
            });
        } catch (IOException error) { append("临时文件回收未完成：" + error.getMessage()); }
    }
    @Override protected void onStop() { super.onStop(); stop(); }
    @Override protected void onDestroy() { stop(); inputs.shutdownNow(); if (screen != null) screen.clear(); super.onDestroy(); }
    @Override public boolean onKeyDown(int keyCode, KeyEvent event) {
        if (keyCode == KeyEvent.KEYCODE_BACK) return super.onKeyDown(keyCode, event);
        RfbClient display = client;
        if (display != null) try {
            int unicode = event.getUnicodeChar();
            if (unicode > 0) { final String text = new String(Character.toChars(unicode));
                inputs.execute(() -> { try { display.sendText(text); } catch (IOException ignored) { } }); return true; }
            int symbol = keyCode == KeyEvent.KEYCODE_ENTER ? 0xff0d : keyCode == KeyEvent.KEYCODE_DEL ? 0xff08 :
                keyCode == KeyEvent.KEYCODE_TAB ? 0xff09 : keyCode == KeyEvent.KEYCODE_ESCAPE ? 0xff1b : 0;
            if (symbol != 0) { inputs.execute(() -> { try { display.sendKey(symbol, true); display.sendKey(symbol, false); }
                catch (IOException ignored) { } }); return true; }
        } catch (RuntimeException error) { append("输入：" + error.getMessage()); }
        return super.onKeyDown(keyCode, event);
    }
    private final class Screen extends View {
        private final Paint paint = new Paint(Paint.FILTER_BITMAP_FLAG);
        private Bitmap bitmap;
        Screen() { super(GunyahActivity.this); setFocusableInTouchMode(true); }
        synchronized void frame(int width, int height, int[] pixels) {
            if (stopping.get()) return;
            if (bitmap == null || bitmap.getWidth() != width || bitmap.getHeight() != height) {
                if (bitmap != null) bitmap.recycle();
                bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
            }
            bitmap.setPixels(pixels, 0, width, 0, 0, width, height); postInvalidate();
        }
        synchronized void clear() { if (bitmap != null) bitmap.recycle(); bitmap = null; }
        @Override protected synchronized void onDraw(Canvas canvas) {
            canvas.drawColor(Color.BLACK);
            if (bitmap != null) canvas.drawBitmap(bitmap, null, new Rect(0, 0, getWidth(), getHeight()), paint);
        }
        @Override public synchronized boolean onTouchEvent(MotionEvent event) {
            RfbClient display = client;
            if (display == null || bitmap == null || getWidth() == 0 || getHeight() == 0) return true;
            int buttons = event.getActionMasked() == MotionEvent.ACTION_UP ||
                event.getActionMasked() == MotionEvent.ACTION_CANCEL ? 0 : 1;
            int x = Math.max(0, Math.min(bitmap.getWidth() - 1, (int)(event.getX() * bitmap.getWidth() / getWidth())));
            int y = Math.max(0, Math.min(bitmap.getHeight() - 1, (int)(event.getY() * bitmap.getHeight() / getHeight())));
            // Only redundant MOVE events may be dropped. DOWN/UP stay in FIFO
            // order, including a short click while the socket writer is busy.
            if (event.getActionMasked() == MotionEvent.ACTION_MOVE && inputs.getQueue().size() > 8) return true;
            if (!inputs.isShutdown()) inputs.execute(() -> {
                try { display.sendPointer(x, y, buttons); } catch (IOException ignored) { }
            });
            return true;
        }
    }
}
