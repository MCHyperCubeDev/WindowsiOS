package org.windowsios.android;

import android.app.Activity;
import android.content.Intent;
import android.content.SharedPreferences;
import android.os.Build;
import android.os.Bundle;
import org.json.JSONObject;
import java.io.File;
import java.io.IOException;

/** Explicit adb entry point. It validates disk/settings without clicking through MainActivity. */
public final class AdbVmLaunchActivity extends Activity {
    @Override public void onCreate(Bundle saved) {
        super.onCreate(saved);
        File work = null;
        try {
            work = VmControlFiles.work(this, getIntent().getStringExtra("request"));
            JSONObject request = VmControlFiles.read(work);
            boolean arm64 = false;
            for (String abi : Build.SUPPORTED_ABIS) arm64 |= "arm64-v8a".equals(abi);
            if (!arm64) throw new IOException("ARM64 Android required");
            File storage = getExternalFilesDir(null);
            File directory = new File(storage == null ? getFilesDir() : storage, "vm");
            SystemSnapshots.requireReady(directory);
            boolean firmware = request.optBoolean("firmwareOnly");
            boolean restore = request.optBoolean("resumeSaved");
            if (!new File(directory, "code.fd").isFile() ||
                (!firmware && !new File(directory, "windows.img").isFile()))
                throw new IOException("Firmware/disk missing");
            File pause = LiveSnapshots.pauseFile(this);
            if (!firmware && pause.isFile() && !restore) throw new IOException("Saved pause exists; use start --resume-saved");
            if (restore && (firmware || !pause.isFile())) throw new IOException("No saved pause to restore");
            File checkpoints = LiveSnapshots.directory(this);
            if (!checkpoints.isDirectory() && !checkpoints.mkdirs()) throw new IOException("Cannot create checkpoints directory");
            String activityName = MainActivity.class.getName();
            String prefix = getPackageName() + ".";
            String preferenceName = activityName.startsWith(prefix) ? activityName.substring(prefix.length()) : activityName;
            SharedPreferences prefs = getSharedPreferences(preferenceName, MODE_PRIVATE);
            long memory = MemorySize.parse(request.optString("memoryMiB", prefs.getString("memoryMiB", "4096")));
            int cores = CoreCount.parse(request.optString("cores", prefs.getString("cores", "4")),
                CoreCount.maximum(Runtime.getRuntime().availableProcessors()));
            int jit = JitSize.parse(request.optString("jitMiB", prefs.getString("jitMiB", "512")));
            String gpu = GpuProtocol.parse(request.optString("gpuProtocol", prefs.getString(GpuProtocol.EXTRA, null)));
            String affinity = CpuAffinity.normalized(prefs.getString("jitCpuAffinity", ""));
            Intent launch = new Intent(this, VmActivity.class)
                .putExtra("directory", directory.getAbsolutePath())
                .putExtra("memory", firmware ? 1024L : memory).putExtra("cores", cores).putExtra("jitMiB", jit)
                .putExtra("jitCpuAffinity", affinity).putExtra("firmwareOnly", firmware)
                .putExtra("restoreSnapshot", restore ? LiveSnapshots.PAUSE_SLOT : null)
                .putExtra(GpuProtocol.EXTRA, gpu).putExtra("guestRefreshHz", prefs.getInt("guestRefreshHz", 120));
            startActivity(launch);
            VmControlFiles.result(work, new JSONObject().put("accepted", true).put("memoryMiB", memory)
                .put("cores", cores).put("jitMiB", jit).put("gpuProtocol", gpu));
        } catch (Exception error) {
            if (work != null) try { VmControlFiles.result(work, VmControlFiles.error(error)); }
            catch (IOException ignored) {}
            android.util.Log.e("VmControl", "ADB launch failed", error);
        } finally { finish(); }
    }
}
