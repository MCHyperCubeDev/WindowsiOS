package org.windowsios.android;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import org.json.JSONObject;
import java.io.File;

/** Debug-only, shell-only native controls. Guest commands remain authenticated by the agent bridge. */
public final class VmControlDebug extends ContentProvider {
    private static final Object operation = new Object();
    @Override public boolean onCreate() { return true; }

    @Override public Bundle call(String method, String token, Bundle extras) {
        if (Binder.getCallingUid() != 2000) throw new SecurityException("ADB shell required");
        if (!"control".equals(method)) throw new IllegalArgumentException("Unknown method");
        File work = VmControlFiles.work(getContext(), token);
        synchronized (operation) {
            try {
                JSONObject request = VmControlFiles.read(work);
                VmControlFiles.result(work, new JSONObject().put("data", execute(request)));
            } catch (Exception error) {
                try { VmControlFiles.result(work, VmControlFiles.error(error)); }
                catch (Exception failure) { throw new IllegalStateException(failure); }
            }
        }
        return Bundle.EMPTY;
    }

    private JSONObject execute(JSONObject request) throws Exception {
        String action = request.getString("action");
        if ("permissions".equals(action)) return new JSONObject()
            .put("overlayGranted", android.provider.Settings.canDrawOverlays(getContext()))
            .put("package", getContext().getPackageName());
        VmService service = VmService.current();
        if ("status".equals(action)) {
            JSONObject result = new JSONObject().put("running", service != null && !service.finished());
            if (service != null) result.put("finished", service.finished()).put("failure", service.failure())
                .put("status", VmNative.status()).put("pauseState", VmNative.pauseState())
                .put("inputReady", VmNative.inputReady()).put("debug", VmNative.debugState());
            return result;
        }
        if (service == null || service.finished()) throw new IllegalStateException("VM is not running");
        switch (action) {
            case "pause": case "resume": {
                String error = VmNative.setPaused("pause".equals(action));
                if (error != null && !error.isEmpty()) throw new IllegalStateException(error);
                return new JSONObject().put("pauseState", VmNative.pauseState());
            }
            case "save": {
                String error = VmNative.saveState();
                if (error != null && !error.isEmpty()) throw new IllegalStateException(error);
                return new JSONObject().put("pauseState", VmNative.pauseState());
            }
            case "power": VmNative.power(); break;
            case "stop":
                new Handler(Looper.getMainLooper()).postDelayed(() -> VmService.stop(getContext()), 500);
                break;
            case "release-input": VmNative.releaseKeys(); VmNative.pointer(0, 0, 0, 0); break;
            case "key": {
                if (!VmNative.inputReady()) throw new IllegalStateException("Guest input unavailable");
                int usage = request.getInt("usage");
                if (usage < 1 || usage > 0xe7) throw new IllegalArgumentException("HID usage must be 1..231");
                VmNative.key(usage, request.getBoolean("down")); break;
            }
            case "text": {
                if (!VmNative.inputReady()) throw new IllegalStateException("Guest input unavailable");
                String text = request.getString("text");
                if (text.length() > 1024) throw new IllegalArgumentException("Text exceeds 1024 characters");
                for (int key : HidText.encode(text)) {
                    int result = VmNative.typeKey(key & 255, (key & 256) != 0);
                    if (result != 0) throw new IllegalStateException("Key injection failed: " + result);
                }
                break;
            }
            case "pointer": {
                if (!VmNative.inputReady()) throw new IllegalStateException("Guest input unavailable");
                double x = request.getDouble("x"), y = request.getDouble("y");
                int buttons = request.optInt("buttons"), wheel = request.optInt("wheel");
                if (!Double.isFinite(x) || !Double.isFinite(y) || x < 0 || x > 1 || y < 0 || y > 1 ||
                    buttons < 0 || buttons > 7 || wheel < -127 || wheel > 127)
                    throw new IllegalArgumentException("Invalid pointer");
                VmNative.pointer(x, y, buttons, wheel); break;
            }
            case "screen": {
                int id = request.getInt("id"); boolean found = false;
                int[] screens = VmNative.screens();
                if (screens == null) throw new IllegalStateException("Display sources busy; retry");
                for (int i = 0; i < screens.length; i += 3) found |= screens[i] == id;
                if (!found) throw new IllegalArgumentException("Display source unavailable");
                VmNative.releaseKeys(); VmNative.selectScreen(id); break;
            }
            case "fusion": {
                FusionBridge bridge = service.fusion();
                if (bridge == null) throw new IllegalStateException("Fusion endpoint unavailable");
                if (request.has("enabled")) bridge.enabled(request.getBoolean("enabled"));
                if (request.optBoolean("probe")) bridge.requestProbe();
                return bridge.status();
            }
            default: throw new IllegalArgumentException("Unknown VM command: " + action);
        }
        return new JSONObject().put("accepted", true);
    }

    @Override public Cursor query(Uri uri, String[] projection, String selection, String[] args, String sort) { throw new UnsupportedOperationException(); }
    @Override public String getType(Uri uri) { return null; }
    @Override public Uri insert(Uri uri, ContentValues values) { throw new UnsupportedOperationException(); }
    @Override public int delete(Uri uri, String selection, String[] args) { throw new UnsupportedOperationException(); }
    @Override public int update(Uri uri, ContentValues values, String selection, String[] args) { throw new UnsupportedOperationException(); }
}
