package org.windowsios.android;

import android.app.AlertDialog;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Color;
import android.graphics.Rect;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Base64;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import org.json.JSONArray;
import org.json.JSONObject;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.CountDownLatch;

/** Runs separately from :vm so the same-package live feature can be loaded without replacing a running VM. */
public final class FusionLiveService extends Service {
    static final String STOP = "org.windowsios.android.FUSION_DESKTOP";
    static final String ARRANGE = "org.windowsios.android.FUSION_ARRANGE";
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final Map<Integer, Floating> windows = new LinkedHashMap<>();
    private final ArrayBlockingQueue<JSONObject> commands = new ArrayBlockingQueue<>(128);
    private final Set<Socket> sockets = new HashSet<>();
    private final ThreadPoolExecutor clients = new ThreadPoolExecutor(2, 2, 0, TimeUnit.SECONDS,
        new ArrayBlockingQueue<>(2));
    private volatile boolean closed;
    private volatile long lastFrame, receivedFrames, lastReport;
    private volatile String connection = "agent_offline", agentVersion = "", epoch = "";
    private volatile boolean taskbarHidden;
    private ServerSocket server;
    private Socket active;
    private WindowManager manager;
    private LinearLayout toolbar;
    private TextView summary;
    private byte[] token;
    private int captures, candidates;
    private boolean hideTaskbar;

    @Override public void onCreate() {
        super.onCreate();
        manager = getSystemService(WindowManager.class);
    }

    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent != null && STOP.equals(intent.getAction())) { stopSelf(); return START_NOT_STICKY; }
        if (intent != null && ARRANGE.equals(intent.getAction())) { arrange(); return START_NOT_STICKY; }
        if (server != null) return START_NOT_STICKY;
        hideTaskbar = intent == null || intent.getBooleanExtra("hideTaskbar", true);
        try {
            if (!Settings.canDrawOverlays(this)) throw new IllegalStateException("请先授予悬浮窗权限");
            File credentials = new File(getFilesDir(), "guest-debug/token.txt");
            try (FileInputStream input = new FileInputStream(credentials)) {
                byte[] bytes = new byte[129]; int size = input.read(bytes);
                String text = size > 0 ? new String(bytes, 0, size, StandardCharsets.US_ASCII).trim() : "";
                if (!text.matches("[a-f0-9]{48}")) throw new IllegalStateException("VM bridge credentials unavailable");
                token = text.getBytes(StandardCharsets.US_ASCII);
            }
            NotificationManager notifications = getSystemService(NotificationManager.class);
            notifications.createNotificationChannel(new NotificationChannel("fusion-live", "Windows 融合窗口",
                NotificationManager.IMPORTANCE_LOW));
            PendingIntent exit = PendingIntent.getService(this, 876, new Intent(this, FusionLiveService.class).setAction(STOP),
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
            startForeground(876, new Notification.Builder(this, "fusion-live")
                .setSmallIcon(android.R.drawable.ic_menu_view).setContentTitle("Windows 悬浮窗")
                .setContentText("Windows 程序保持运行；退出融合会恢复任务栏")
                .setOngoing(true).addAction(new Notification.Action.Builder(null, "退出融合", exit).build()).build());
            toolbar = new LinearLayout(this);
            toolbar.setPadding(dp(6), 0, dp(6), 0);
            toolbar.setBackgroundColor(Color.rgb(30, 35, 48));
            summary = new TextView(this); summary.setTextColor(Color.WHITE); summary.setText("等待 WinanVMAgent 1.6…");
            summary.setGravity(Gravity.CENTER_VERTICAL);
            toolbar.addView(summary, new LinearLayout.LayoutParams(0, -1, 1));
            button(toolbar, "排列", this::arrange);
            button(toolbar, "退出融合", this::stopSelf);
            WindowManager.LayoutParams bar = params(screen().width() - dp(12), dp(44));
            bar.x = dp(6); bar.y = dp(8); manager.addView(toolbar, bar);
            server = new ServerSocket();
            server.setReuseAddress(true);
            server.bind(new InetSocketAddress(InetAddress.getByName("127.0.0.1"), 8771));
            new Thread(this::accept, "Fusion-live-listener").start();
            ui.post(tick);
        } catch (Exception error) {
            connection = error.getMessage() == null ? "start_failed" : error.getMessage();
            Log.e("FusionLive", "Cannot start floating windows", error);
            publish(); stopSelf();
        }
        return START_NOT_STICKY;
    }

    private void accept() {
        while (!closed) {
            Socket client = null;
            try {
                client = server.accept(); client.setSoTimeout(5000);
                synchronized (sockets) { if (closed) { client.close(); return; } sockets.add(client); }
                Socket accepted = client;
                clients.execute(() -> handle(accepted));
            } catch (Exception error) {
                if (client != null) {
                    synchronized (sockets) { sockets.remove(client); }
                    try { client.close(); } catch (Exception ignored) {}
                }
                if (!closed) Log.w("FusionLive", "Connection rejected", error);
            }
        }
    }

    private void handle(Socket client) {
        boolean authenticated = false;
        try (Socket ignored = client;
             DataInputStream input = new DataInputStream(client.getInputStream());
             DataOutputStream output = new DataOutputStream(client.getOutputStream())) {
            JSONObject hello = new JSONObject(FusionProtocol.read(input));
            String supplied = hello.optString("token");
            if (hello.optInt("protocolVersion") != 2 || !"HELLO".equals(hello.optString("type")) ||
                supplied.length() != 48 || !MessageDigest.isEqual(token, supplied.getBytes(StandardCharsets.UTF_8)))
                throw new IllegalArgumentException("Authentication failed");
            String version = hello.getString("agentVersion");
            if (version.length() > 32) throw new IllegalArgumentException("Invalid version");
            synchronized (sockets) {
                if (active != null) throw new IllegalStateException("Live session already active");
                active = client;
            }
            authenticated = true; agentVersion = version;
            commands.clear();
            FusionProtocol.write(output, "{\"accepted\":1}");
            client.setSoTimeout(30000);
            while (!closed) {
                JSONObject report = new JSONObject(FusionProtocol.read(input));
                acceptReport(report);
                JSONObject command = commands.poll();
                if (command == null) command = new JSONObject().put("action", 0);
                FusionProtocol.write(output, command.toString());
            }
        } catch (Exception error) {
            if (authenticated && !closed) Log.w("FusionLive", "Live session disconnected", error);
        } finally {
            synchronized (sockets) { sockets.remove(client); if (active == client) active = null; }
            if (authenticated) { connection = "agent_offline"; taskbarHidden = false; commands.clear(); ui.post(this::publish); }
        }
    }

    private void acceptReport(JSONObject report) throws Exception {
        if (report.getInt("protocolVersion") != 2 || !"LIVE".equals(report.getString("type")))
            throw new IllegalArgumentException("Unexpected report");
        String nextEpoch = report.getString("sessionEpoch");
        if (!nextEpoch.matches("[a-fA-F0-9]{16}-[0-9]{1,10}")) throw new IllegalArgumentException("Invalid session");
        JSONArray catalog = report.getJSONArray("windows");
        if (catalog.length() > 16) throw new IllegalArgumentException("Too many windows");
        Set<Integer> ids = new HashSet<>();
        for (int i = 0; i < catalog.length(); i++) {
            JSONObject entry = catalog.getJSONObject(i);
            int id = entry.getInt("id");
            if (id <= 0 || !ids.add(id) || entry.getString("title").length() > 1024 || entry.getLong("pid") <= 0)
                throw new IllegalArgumentException("Invalid window identity");
        }
        Bitmap bitmap = null; int frameId = 0, sequence = 0;
        if (report.has("frame")) {
            JSONObject frame = report.getJSONObject("frame");
            frameId = frame.getInt("id"); sequence = frame.getInt("sequence");
            if (!ids.contains(frameId) || sequence <= 0) throw new IllegalArgumentException("Expired frame");
            String encoded = frame.getString("jpeg");
            if (encoded.length() > 180000) throw new IllegalArgumentException("Oversized image");
            byte[] jpeg = Base64.decode(encoded, Base64.DEFAULT);
            int width = frame.getInt("width"), height = frame.getInt("height");
            FusionWindowLayout.frame(width, height, jpeg.length);
            BitmapFactory.Options options = new BitmapFactory.Options(); options.inJustDecodeBounds = true;
            BitmapFactory.decodeByteArray(jpeg, 0, jpeg.length, options);
            if (options.outWidth != width || options.outHeight != height || !"image/jpeg".equals(options.outMimeType))
                throw new IllegalArgumentException("Invalid image dimensions");
            bitmap = BitmapFactory.decodeByteArray(jpeg, 0, jpeg.length);
            if (bitmap == null) throw new IllegalArgumentException("Image decode failed");
        }
        candidates = report.getInt("candidateCount");
        if (candidates < catalog.length() || candidates > 4096) throw new IllegalArgumentException("Invalid candidate count");
        captures = catalog.length();
        connection = "connected"; taskbarHidden = report.getBoolean("taskbarHidden");
        lastReport = SystemClock.elapsedRealtime();
        if (bitmap != null) { receivedFrames++; lastFrame = lastReport; }
        Bitmap image = bitmap; int target = frameId, serial = sequence;
        CountDownLatch applied = new CountDownLatch(1);
        ui.post(() -> {
            try {
            if (closed) { if (image != null) image.recycle(); return; }
            if (!epoch.equals(nextEpoch)) {
                clearWindows(); epoch = nextEpoch; commands.clear();
            }
            boolean changed = false;
            for (Integer id : new ArrayList<>(windows.keySet())) if (!ids.contains(id)) {
                windows.remove(id).close(); changed = true;
            }
            for (int i = 0; i < catalog.length(); i++) {
                JSONObject entry = catalog.optJSONObject(i);
                int id = entry.optInt("id");
                Floating floating = windows.get(id);
                if (floating == null) { floating = new Floating(id); windows.put(id, floating); changed = true; }
                floating.title.setText(entry.optString("title"));
            }
            if (changed) arrange();
            if (image != null) {
                Floating floating = windows.get(target);
                if (floating != null) {
                    floating.image.setImageBitmap(image); floating.bitmap = image; floating.sequence = serial;
                    floating.updated = SystemClock.elapsedRealtime(); floating.frames++;
                    if (hideTaskbar && !taskbarHidden) enqueue(command(1, 0));
                } else image.recycle();
            }
            publish();
            } catch (RuntimeException failure) {
                Log.e("FusionLive", "Cannot present window", failure);
                stopSelf();
            } finally { applied.countDown(); }
        });
        if (!applied.await(10, TimeUnit.SECONDS)) throw new IllegalStateException("Presenter is unresponsive");
    }

    private JSONObject command(int action, int id) {
        try { return new JSONObject().put("action", action).put("id", id); }
        catch (Exception error) { throw new IllegalStateException(error); }
    }

    private void enqueue(JSONObject value) {
        if (!commands.offer(value)) {
            commands.clear(); commands.offer(command(6, 0));
        }
    }

    private final Runnable tick = new Runnable() {
        @Override public void run() {
            if (closed) return;
            if (summary != null) summary.setText((SystemClock.elapsedRealtime() - lastReport > 10000 ? "连接中" : "融合") +
                " · " + windows.size() + " 窗口");
            publish(); ui.postDelayed(this, 1000);
        }
    };

    private void publish() {
        try {
            JSONObject status = new JSONObject().put("running", !closed && server != null).put("state", connection)
                .put("agentVersion", agentVersion).put("sessionEpoch", epoch).put("overlayGranted", Settings.canDrawOverlays(this))
                .put("receivedFrames", receivedFrames).put("lastFrameAgeMs", lastFrame == 0 ? -1 : SystemClock.elapsedRealtime() - lastFrame)
                .put("taskbarHidden", taskbarHidden).put("windowCount", windows.size())
                .put("candidateCount", candidates).put("captureCount", captures).put("limit", 16);
            JSONArray entries = new JSONArray();
            for (Floating floating : windows.values()) entries.put(new JSONObject().put("id", floating.id)
                .put("title", floating.title.getText()).put("frames", floating.frames)
                .put("imageWidth", floating.bitmap == null ? 0 : floating.bitmap.getWidth())
                .put("imageHeight", floating.bitmap == null ? 0 : floating.bitmap.getHeight()));
            status.put("windows", entries);
            File directory = new File(getFilesDir(), "fusion-live");
            if (!directory.isDirectory() && !directory.mkdirs()) return;
            File temporary = new File(directory, "status.tmp"), target = new File(directory, "status.json");
            try (FileOutputStream output = new FileOutputStream(temporary)) {
                output.write(status.toString().getBytes(StandardCharsets.UTF_8));
            }
            if (!temporary.renameTo(target)) Log.w("FusionLive", "Cannot publish status");
        } catch (Exception error) { Log.w("FusionLive", "Cannot publish status", error); }
    }

    private int dp(int value) { return (int)(getResources().getDisplayMetrics().density * value + .5f); }
    private Rect screen() {
        if (android.os.Build.VERSION.SDK_INT >= 30) return manager.getCurrentWindowMetrics().getBounds();
        DisplayMetrics metrics = new DisplayMetrics(); manager.getDefaultDisplay().getMetrics(metrics);
        return new Rect(0, 0, metrics.widthPixels, metrics.heightPixels);
    }
    private WindowManager.LayoutParams params(int width, int height) {
        WindowManager.LayoutParams value = new WindowManager.LayoutParams(width, height,
            WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
            WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL,
            android.graphics.PixelFormat.TRANSLUCENT);
        value.gravity = Gravity.TOP | Gravity.LEFT;
        return value;
    }
    private void button(LinearLayout parent, String label, Runnable action) {
        Button button = new Button(this); button.setText(label); button.setTextSize(12);
        button.setMinWidth(0); button.setMinimumWidth(0); button.setPadding(dp(8), 0, dp(8), 0);
        button.setContentDescription(label); button.setOnClickListener(view -> action.run());
        parent.addView(button, new LinearLayout.LayoutParams(-2, -1));
    }
    private void arrange() {
        if (windows.isEmpty()) return;
        Rect bounds = screen(); int gap = dp(6), top = dp(62);
        int cols = windows.size() == 1 ? 1 : 2, rows = (windows.size() + cols - 1) / cols;
        int width = (bounds.width() - gap * (cols + 1)) / cols;
        int height = Math.max(dp(120), (bounds.height() - top - dp(40) - gap * rows) / rows);
        int index = 0;
        for (Floating floating : windows.values()) {
            floating.layout.width = width; floating.layout.height = height;
            floating.layout.x = gap + index % cols * (width + gap);
            floating.layout.y = top + index / cols * (height + gap); index++;
            manager.updateViewLayout(floating.root, floating.layout);
        }
    }

    private final class Floating {
        final int id;
        final LinearLayout root = new LinearLayout(FusionLiveService.this);
        final TextView title = new TextView(FusionLiveService.this);
        final ImageView image = new ImageView(FusionLiveService.this);
        final WindowManager.LayoutParams layout = params(dp(250), dp(220));
        Bitmap bitmap;
        int sequence;
        long frames, updated;
        boolean pressed;
        Floating(int id) {
            this.id = id;
            root.setOrientation(LinearLayout.VERTICAL); root.setBackgroundColor(Color.rgb(20, 24, 32));
            LinearLayout bar = new LinearLayout(FusionLiveService.this);
            bar.setBackgroundColor(Color.rgb(47, 58, 79));
            title.setTextColor(Color.WHITE); title.setTextSize(12); title.setSingleLine(true);
            title.setEllipsize(android.text.TextUtils.TruncateAt.END); title.setGravity(Gravity.CENTER_VERTICAL);
            title.setPadding(dp(6), 0, 0, 0); title.setContentDescription("拖动窗口标题栏");
            bar.addView(title, new LinearLayout.LayoutParams(0, -1, 1));
            button(bar, "输入", this::text);
            button(bar, "×", () -> enqueue(command(3, id)));
            root.addView(bar, new LinearLayout.LayoutParams(-1, dp(36)));
            image.setScaleType(ImageView.ScaleType.FIT_CENTER); image.setContentDescription("Windows 窗口画面");
            root.addView(image, new LinearLayout.LayoutParams(-1, 0, 1));
            TextView resize = new TextView(FusionLiveService.this);
            resize.setText("↘"); resize.setTextColor(Color.LTGRAY); resize.setGravity(Gravity.RIGHT);
            resize.setContentDescription("拖动调整悬浮窗尺寸");
            root.addView(resize, new LinearLayout.LayoutParams(-1, dp(18)));
            title.setOnTouchListener(new android.view.View.OnTouchListener() {
                float x, y; int left, top;
                @Override public boolean onTouch(android.view.View view, MotionEvent event) {
                    if (event.getActionMasked() == MotionEvent.ACTION_DOWN) {
                        x = event.getRawX(); y = event.getRawY(); left = layout.x; top = layout.y; return true;
                    }
                    if (event.getActionMasked() == MotionEvent.ACTION_MOVE) {
                        layout.x = Math.max(0, Math.min(screen().width() - dp(80), left + (int)(event.getRawX() - x)));
                        layout.y = Math.max(dp(55), Math.min(screen().height() - dp(60), top + (int)(event.getRawY() - y)));
                        manager.updateViewLayout(root, layout); return true;
                    }
                    if (event.getActionMasked() == MotionEvent.ACTION_UP) view.performClick();
                    return true;
                }
            });
            resize.setOnTouchListener(new android.view.View.OnTouchListener() {
                float x, y; int width, height;
                @Override public boolean onTouch(android.view.View view, MotionEvent event) {
                    if (event.getActionMasked() == MotionEvent.ACTION_DOWN) {
                        x = event.getRawX(); y = event.getRawY(); width = layout.width; height = layout.height; return true;
                    }
                    if (event.getActionMasked() == MotionEvent.ACTION_MOVE) {
                        layout.width = Math.max(dp(160), Math.min(screen().width(), width + (int)(event.getRawX() - x)));
                        layout.height = Math.max(dp(120), Math.min(screen().height() - dp(60), height + (int)(event.getRawY() - y)));
                        manager.updateViewLayout(root, layout); return true;
                    }
                    if (event.getActionMasked() == MotionEvent.ACTION_UP) view.performClick();
                    return true;
                }
            });
            image.setOnTouchListener((view, event) -> {
                if (bitmap == null || SystemClock.elapsedRealtime() - updated > 10000) return true;
                int action = event.getActionMasked();
                int[] point = FusionWindowLayout.point(event.getX(), event.getY(), image.getWidth(), image.getHeight(),
                    bitmap.getWidth(), bitmap.getHeight());
                if (action == MotionEvent.ACTION_CANCEL || point == null) {
                    if (pressed) enqueue(command(6, 0)); pressed = false; return true;
                }
                if (action != MotionEvent.ACTION_DOWN && action != MotionEvent.ACTION_UP && action != MotionEvent.ACTION_MOVE) return true;
                if (action == MotionEvent.ACTION_DOWN) pressed = true;
                if (!pressed) return true;
                try {
                    enqueue(command(2, id).put("frame", sequence).put("x", point[0]).put("y", point[1])
                        .put("buttons", action == MotionEvent.ACTION_UP ? 0 : 1));
                } catch (Exception ignored) {}
                if (action == MotionEvent.ACTION_UP) { pressed = false; view.performClick(); }
                return true;
            });
            manager.addView(root, layout);
        }
        void text() {
            EditText input = new EditText(FusionLiveService.this); input.setHint("发送文本到此 Windows 窗口");
            input.setFilters(new android.text.InputFilter[]{new android.text.InputFilter.LengthFilter(100)});
            AlertDialog dialog = new AlertDialog.Builder(FusionLiveService.this).setTitle(title.getText()).setView(input)
                .setPositiveButton("发送", (which, button) -> {
                    String text = input.getText().toString();
                    for (int i = 0; i < text.length(); i++) try {
                        enqueue(command(4, id).put("key", (int)text.charAt(i)));
                    } catch (Exception ignored) {}
                }).setNeutralButton("Enter", (which, button) -> {
                    try { enqueue(command(5, id).put("key", 13)); } catch (Exception ignored) {}
                }).setNegativeButton("取消", null).create();
            dialog.getWindow().setType(WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY);
            dialog.show();
        }
        void close() {
            manager.removeView(root);
            image.setImageDrawable(null); bitmap = null;
        }
    }
    private void clearWindows() {
        for (Floating floating : windows.values()) floating.close();
        windows.clear();
    }
    @Override public void onConfigurationChanged(android.content.res.Configuration config) {
        super.onConfigurationChanged(config);
        enqueue(command(6, 0)); arrange();
    }
    @Override public void onDestroy() {
        closed = true;
        ui.removeCallbacksAndMessages(null);
        try { if (server != null) server.close(); } catch (Exception ignored) {}
        synchronized (sockets) {
            for (Socket socket : sockets) try { socket.close(); } catch (Exception ignored) {}
        }
        clients.shutdownNow();
        clearWindows();
        if (toolbar != null) try { manager.removeView(toolbar); } catch (Exception ignored) {}
        taskbarHidden = false; connection = "stopped"; publish();
        stopForeground(STOP_FOREGROUND_REMOVE);
        super.onDestroy();
    }
    @Override public IBinder onBind(Intent intent) { return null; }
}
