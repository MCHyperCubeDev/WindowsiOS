package org.windowsios.android;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import org.json.JSONObject;
import java.io.IOException;

final class VmClipboard {
    private final Activity activity;
    private final ClipboardManager clipboard;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final ClipboardManager.OnPrimaryClipChangedListener listener = this::schedule;
    private boolean started, focused, enabled, updateRequested;
    private String lastPhoneText;
    private ClipboardState attached;

    VmClipboard(Activity activity) {
        this.activity = activity;
        clipboard = activity.getSystemService(ClipboardManager.class);
        enabled = activity.getSharedPreferences("clipboard-sync", Activity.MODE_PRIVATE).getBoolean("enabled", true);
    }
    boolean enabled() { return enabled; }
    void enabled(boolean value) {
        enabled = value;
        activity.getSharedPreferences("clipboard-sync", Activity.MODE_PRIVATE).edit().putBoolean("enabled", value).apply();
        schedule();
    }
    void start() { if (started) return; started = true; clipboard.addPrimaryClipChangedListener(listener); schedule(); }
    void stop() {
        started = false; clipboard.removePrimaryClipChangedListener(listener); handler.removeCallbacks(tick);
        if (attached != null) attached.active(false, SystemClock.elapsedRealtime());
    }
    void focus(boolean value) { focused = value; schedule(); }
    private void schedule() { handler.removeCallbacks(tick); if (started) handler.post(tick); }

    private final Runnable tick = new Runnable() {
        @Override public void run() {
            VmService service = VmService.current();
            if (service != null) {
                attached = service.clipboard();
                boolean active = started && focused && enabled && !service.finished();
                attached.active(active, SystemClock.elapsedRealtime());
                if (active) {
                    try {
                        ClipData clip = clipboard.getPrimaryClip();
                        CharSequence value = clip != null && clip.getItemCount() > 0 ? clip.getItemAt(0).getText() : null;
                        if (value != null) {
                            String text = ClipboardState.normalize(value.toString());
                            if (!text.equals(lastPhoneText)) { lastPhoneText = text; attached.host(text); }
                        }
                        ClipboardState.Snapshot pending = attached.snapshot(SystemClock.elapsedRealtime());
                        if (pending.fromGuest && pending.text != null && !pending.text.equals(lastPhoneText)) {
                            clipboard.setPrimaryClip(ClipData.newPlainText("WinanVM", pending.text));
                            lastPhoneText = pending.text;
                        }
                    } catch (IllegalArgumentException | SecurityException error) {
                        Log.w("WindowsARM64", "Clipboard text cannot be synchronized", error);
                    }
                    if (!updateRequested) {
                        GuestDebugServer server = VmService.debugServer();
                        try {
                            JSONObject status = server == null ? null : server.status();
                            if (status != null && status.optBoolean("online") &&
                                    !GuestDebugCommand.supportsClipboard(status.optString("agent_version"))) {
                                server.queue("update", "", 120); updateRequested = true;
                            }
                        } catch (IOException error) { Log.w("WindowsARM64", "Cannot update clipboard agent", error); }
                    }
                }
            }
            if (started) handler.postDelayed(this, 750);
        }
    };
}
