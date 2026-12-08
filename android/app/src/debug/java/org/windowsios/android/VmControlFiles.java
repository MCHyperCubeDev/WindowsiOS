package org.windowsios.android;

import android.content.Context;
import org.json.JSONObject;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

final class VmControlFiles {
    static File work(Context context, String token) {
        if (token == null || !token.matches("[a-f0-9]{32}")) throw new IllegalArgumentException("Invalid request ID");
        return new File(context.getCacheDir(), "vm-control-" + token);
    }

    static JSONObject read(File work) throws Exception {
        File request = new File(work, "request.json");
        if (!request.isFile() || request.length() > 32768) throw new IOException("Invalid control request");
        JSONObject value = new JSONObject(new String(Files.readAllBytes(request.toPath()), StandardCharsets.UTF_8));
        Files.delete(request.toPath());
        return value;
    }

    static void result(File work, JSONObject result) throws IOException {
        File staged = new File(work, "response.tmp");
        Files.write(staged.toPath(), result.toString().getBytes(StandardCharsets.UTF_8));
        Files.move(staged.toPath(), new File(work, "response.json").toPath());
    }

    static JSONObject error(Exception failure) {
        try { return new JSONObject().put("error", failure.toString()); }
        catch (org.json.JSONException impossible) { throw new AssertionError(impossible); }
    }
}
