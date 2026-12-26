package org.windowsios.android;

import android.content.Context;
import android.util.Log;

import org.json.JSONException;
import org.json.JSONObject;
import org.json.JSONArray;
import android.os.SystemClock;
import android.util.Base64;
import java.nio.ByteBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.NetworkInterface;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Comparator;
import java.util.Enumeration;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.UUID;
import java.util.regex.Pattern;

final class GuestDebugServer {
    static final int PORT = 8769;
    private static final String TAG = "WindowsARM64";
    private static final int MAX_BODY = 16 * 1024 * 1024;
    private static final Pattern TASK_ID = Pattern.compile("[a-f0-9]{32}");
    private static final Pattern TOKEN = Pattern.compile("[a-f0-9]{48}");

    private final Context context;
    private final File state;
    private final File tasks;
    private final File results;
    private final File tokenFile;
    private final String token;
    private ServerSocket socket;
    private Thread thread;
    private long taskSequence, lastTelemetry;
    private boolean updateScheduled;

    GuestDebugServer(Context context) throws IOException {
        this.context = context.getApplicationContext();
        state = new File(this.context.getFilesDir(), "guest-debug");
        tasks = new File(state, "tasks");
        results = new File(state, "results");
        tokenFile = new File(state, "token.txt");
        if ((!state.isDirectory() && !state.mkdirs()) ||
            (!tasks.isDirectory() && !tasks.mkdirs()) ||
            (!results.isDirectory() && !results.mkdirs()))
            throw new IOException("无法创建内置调试目录");
        token = loadOrCreateToken();
    }

    void start() throws IOException {
        if (thread != null && thread.isAlive()) return;
        socket = new ServerSocket();
        socket.setReuseAddress(true);
        socket.bind(new InetSocketAddress(PORT));
        thread = new Thread(this::acceptLoop, "Guest-debug-server");
        thread.start();
    }

    void stop() {
        if (socket != null) {
            try {
                socket.close();
            } catch (IOException ignored) {
            }
        }
        if (thread != null) thread.interrupt();
        socket = null;
        thread = null;
    }

    String guestBase() {
        return "http://10.0.2.2:" + PORT;
    }

    String token() {
        return token;
    }

    List<String> lanBaseUrls() {
        List<String> urls = new ArrayList<>();
        try {
            Enumeration<NetworkInterface> interfaces = NetworkInterface.getNetworkInterfaces();
            if (interfaces == null) return urls;
            while (interfaces.hasMoreElements()) {
                NetworkInterface network = interfaces.nextElement();
                if (!network.isUp() || network.isLoopback()) continue;
                Enumeration<InetAddress> addresses = network.getInetAddresses();
                while (addresses.hasMoreElements()) {
                    InetAddress address = addresses.nextElement();
                    if (address instanceof Inet4Address && address.isSiteLocalAddress())
                        urls.add("http://" + address.getHostAddress() + ":" + PORT);
                }
            }
        } catch (IOException exception) {
            Log.w(TAG, "Cannot enumerate debug addresses", exception);
        }
        Collections.sort(urls);
        return urls;
    }

    String bootstrapCommand() {
        String script = guestBase() + "/bootstrap/" + token;
        return "cmd /c curl.exe -fsS -o C:\\vm-debug-agent.ps1 " + script +
            " && powershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\\vm-debug-agent.ps1";
    }

    String nativeBootstrapCommand() {
        return "cmd /c curl.exe -fsS -o C:\\winanvm-agent.cmd " + guestBase() +
            "/bootstrap-native/" + token + " && C:\\winanvm-agent.cmd";
    }

    synchronized String queue(String shell, String command, int timeoutSeconds) throws IOException {
        shell = GuestDebugCommand.shell(shell, command);
        if (timeoutSeconds < 1 || timeoutSeconds > 600)
            throw new IllegalArgumentException("超时必须在 1 到 600 秒之间");
        if (shell.equals("launch") && !GuestDebugCommand.supportsLaunch(status().optString("agent_version"))
                && !updateScheduled) {
            queue("update", "", 120);
            updateScheduled = true;
        }
        String id = UUID.randomUUID().toString().replace("-", "");
        try {
            JSONObject task = new JSONObject();
            task.put("id", id);
            task.put("shell", shell);
            task.put("command", command == null ? "" : command);
            task.put("timeout_seconds", timeoutSeconds);
            task.put("created_ms", System.currentTimeMillis());
            taskSequence = Math.max(System.currentTimeMillis(), taskSequence + 1);
            save(new File(tasks, String.format(Locale.ROOT, "%020d-%s.json",
                taskSequence, id)), task);
            return id;
        } catch (JSONException exception) {
            throw new IOException(exception);
        }
    }

    JSONObject status() throws IOException {
        File file = new File(state, "status.json");
        if (!file.isFile()) return new JSONObject();
        try {
            JSONObject value = new JSONObject(readText(file));
            value.put("online", System.currentTimeMillis() / 1000.0 -
                value.optDouble("last_seen", 0) < 10);
            return value;
        } catch (JSONException exception) {
            throw new IOException(exception);
        }
    }

    JSONObject result(String id) throws IOException {
        if (id == null || !TASK_ID.matcher(id).matches()) return null;
        File file = new File(results, id + ".json");
        if (!file.isFile()) return null;
        try {
            return new JSONObject(readText(file));
        } catch (JSONException exception) {
            throw new IOException(exception);
        }
    }

    private String loadOrCreateToken() throws IOException {
        if (tokenFile.isFile()) {
            String existing = readText(tokenFile).trim();
            if (TOKEN.matcher(existing).matches()) return existing;
        }
        byte[] random = new byte[24];
        new SecureRandom().nextBytes(random);
        StringBuilder value = new StringBuilder(48);
        for (byte item : random) value.append(String.format(Locale.ROOT, "%02x", item & 0xff));
        String generated = value.toString();
        writeText(tokenFile, generated);
        return generated;
    }

    private void acceptLoop() {
        while (!Thread.currentThread().isInterrupted()) {
            try (Socket client = socket.accept()) {
                client.setSoTimeout(15000);
                handle(client);
            } catch (IOException exception) {
                if (Thread.currentThread().isInterrupted() || socket == null || socket.isClosed()) return;
                Log.w(TAG, "Debug request failed", exception);
            }
        }
    }

    private void handle(Socket client) throws IOException {
        InputStream input = new BufferedInputStream(client.getInputStream());
        OutputStream output = client.getOutputStream();
        String request = readLine(input);
        if (request == null) return;
        String[] requestParts = request.split(" ");
        if (requestParts.length < 2) {
            reply(output, 400, "{}");
            return;
        }
        String method = requestParts[0];
        String path = requestParts[1];
        Map<String, String> headers = new HashMap<>();
        String line;
        while ((line = readLine(input)) != null && !line.isEmpty()) {
            int colon = line.indexOf(':');
            if (colon > 0)
                headers.put(line.substring(0, colon).trim().toLowerCase(Locale.ROOT),
                    line.substring(colon + 1).trim());
        }
        int length = 0;
        try {
            length = Integer.parseInt(headers.getOrDefault("content-length", "0"));
        } catch (NumberFormatException ignored) {
        }
        if (length < 0 || length > MAX_BODY) {
            reply(output, 413, "{}");
            return;
        }
        byte[] body = readExactly(input, length);

        if ("GET".equals(method) && path.equals("/health")) {
            reply(output, 200, "{\"ok\":true,\"port\":" + PORT + "}");
            return;
        }
        if ("GET".equals(method) && path.startsWith("/bootstrap/")) {
            String supplied = path.substring("/bootstrap/".length());
            if (!constantTimeEquals(supplied, token)) {
                reply(output, 403, "{}");
                return;
            }
            String script;
            try (InputStream asset = context.getAssets().open("debug/guest-agent.ps1")) {
                script = new String(readAll(asset), StandardCharsets.UTF_8)
                    .replace("__SERVER_URL__", guestBase())
                    .replace("__DEBUG_TOKEN__", token);
            }
            reply(output, 200, script);
            return;
        }
        if ("GET".equals(method) && path.startsWith("/agent/")) {
            String supplied = path.substring("/agent/".length());
            if (!constantTimeEquals(supplied, token)) {
                reply(output, 403, "{}");
                return;
            }
            try (InputStream asset = context.getAssets().open("debug/WinanVMAgent.exe")) {
                reply(output, 200, readAll(asset), "application/octet-stream");
            }
            return;
        }
        if ("GET".equals(method) && path.startsWith("/bootstrap-native/")) {
            String supplied = path.substring("/bootstrap-native/".length());
            if (!constantTimeEquals(supplied, token)) {
                reply(output, 403, "{}");
                return;
            }
            String base = guestBase();
            String batch = "@echo off\r\n" +
                "setlocal EnableExtensions\r\n" +
                "net session >nul 2>&1\r\n" +
                "if errorlevel 1 (\r\n" +
                "  powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \"Start-Process -FilePath '%~f0' -Verb RunAs\"\r\n" +
                "  exit /b\r\n" +
                ")\r\n" +
                "set \"D=%ProgramData%\\WinanVMAgent\"\r\n" +
                "if not exist \"%D%\" mkdir \"%D%\" >nul\r\n" +
                "curl.exe -fsS --retry 3 -o \"%D%\\WinanVMAgent.exe\" \"" +
                base + "/agent/" + token + "\"\r\n" +
                "if errorlevel 1 exit /b 10\r\n" +
                "\"%D%\\WinanVMAgent.exe\" --install \"" + base + "\" \"" + token + "\"\r\n" +
                "if errorlevel 1 exit /b 11\r\n" +
                "sc.exe query WinanVMAgent\r\n" +
                "exit /b 0\r\n";
            reply(output, 200, batch.getBytes(StandardCharsets.UTF_8), "text/plain");
            return;
        }
        if (!authenticated(headers)) {
            reply(output, 403, "{}");
            return;
        }
        if ("GET".equals(method) && path.equals("/status")) {
            reply(output, 200, status().toString());
            return;
        }
        if (path.startsWith("/fusion/")) {
            VmService service = VmService.current();
            FusionBridge fusion = service == null ? null : service.fusion();
            if (fusion == null) { reply(output, 503, "{}"); return; }
            try {
                if ("POST".equals(method) && path.equals("/fusion/bootstrap")) {
                    if (!"1".equals(headers.get("x-winanvm-agent"))) { reply(output, 403, "{}"); return; }
                    reply(output, 200, fusion.bootstrap().toString());
                } else if ("GET".equals(method) && path.equals("/fusion/status")) {
                    reply(output, 200, fusion.status().toString());
                } else if ("POST".equals(method) && path.equals("/fusion/config")) {
                    if (body.length > 1024) { reply(output, 413, "{}"); return; }
                    JSONObject config = new JSONObject(new String(body, StandardCharsets.UTF_8));
                    if (config.has("enabled")) fusion.enabled(config.getBoolean("enabled"));
                    if (config.optBoolean("probe")) fusion.requestProbe();
                    reply(output, 200, fusion.status().toString());
                } else reply(output, 404, "{}");
            } catch (JSONException | IllegalStateException error) { reply(output, 400, "{}"); }
            return;
        }
        if ("POST".equals(method) && path.equals("/clipboard")) {
            if (!"1".equals(headers.get("x-winanvm-agent"))) { reply(output, 403, "{}"); return; }
            if (body.length > 90000) { reply(output, 413, "{}"); return; }
            VmService service = VmService.current();
            if (service == null) { reply(output, 503, "{}"); return; }
            try {
                JSONObject value = new JSONObject(new String(body, StandardCharsets.UTF_8));
                String epoch = value.optString("epoch"), incoming = null;
                int revision = value.optInt("revision", -1);
                if (epoch.length() > 64 || revision < -1) throw new IllegalArgumentException();
                if (value.optInt("changed") == 1) {
                    String encoded = value.getString("text");
                    if (encoded.length() > 87384 || !encoded.matches("[A-Za-z0-9+/]*={0,2}")) throw new IllegalArgumentException();
                    byte[] decoded = Base64.decode(encoded, Base64.NO_WRAP);
                    if (decoded.length > ClipboardState.MAX_BYTES) throw new IllegalArgumentException();
                    incoming = StandardCharsets.UTF_8.newDecoder().onMalformedInput(CodingErrorAction.REPORT)
                        .onUnmappableCharacter(CodingErrorAction.REPORT).decode(ByteBuffer.wrap(decoded)).toString();
                }
                ClipboardState.Snapshot next = service.clipboard().exchange(epoch, revision, incoming, SystemClock.elapsedRealtime());
                JSONObject response = new JSONObject().put("epoch", next.epoch).put("revision", next.revision)
                    .put("enabled", next.enabled ? 1 : 0).put("accepted", next.accepted ? 1 : 0);
                if (next.enabled && next.text != null && (!next.epoch.equals(epoch) || next.revision != revision))
                    response.put("text", Base64.encodeToString(next.text.getBytes(StandardCharsets.UTF_8), Base64.NO_WRAP));
                reply(output, 200, response.toString());
            } catch (JSONException | IllegalArgumentException | CharacterCodingException error) { reply(output, 400, "{}"); }
            return;
        }
        if ("POST".equals(method) && (path.equals("/heartbeat") || path.equals("/telemetry"))) {
            if (!"1".equals(headers.get("x-winanvm-agent"))) { reply(output, 403, "{}"); return; }
            if (body.length > 65536) { reply(output, 413, "{}"); return; }
            touchAgent(client.getInetAddress().getHostAddress(), headers.get("x-winanvm-agent-version"));
            if (path.equals("/telemetry")) {
                VmService service = VmService.current();
                if (service == null) { reply(output, 503, "{}"); return; }
                if (lastTelemetry != 0 && SystemClock.elapsedRealtime() - lastTelemetry < 5000) {
                    reply(output, 429, "{}"); return;
                }
                try {
                    JSONObject cleaned = cleanTelemetry(new JSONObject(new String(body, StandardCharsets.UTF_8)));
                    service.acceptGuestTelemetry(cleaned);
                    lastTelemetry = SystemClock.elapsedRealtime();
                } catch (JSONException | IllegalArgumentException exception) { reply(output, 400, "{}"); return; }
            }
            reply(output, 200, "{}"); return;
        }
        if ("GET".equals(method) && (path.equals("/performance") || path.equals("/performance/log"))) {
            VmService service = VmService.current();
            if (service == null) { reply(output, 404, "{}"); return; }
            ByteArrayOutputStream report = new ByteArrayOutputStream();
            if (path.equals("/performance/log")) {
                try { service.exportPerformance(report); }
                catch (IOException exception) { reply(output, 503, "{}"); return; }
            } else report.write(service.performanceSummary().getBytes(StandardCharsets.UTF_8));
            reply(output, 200, report.toByteArray(), "text/plain; charset=utf-8");
            return;
        }
        if ("GET".equals(method) && path.equals("/next")) {
            if (!"1".equals(headers.get("x-winanvm-agent"))) {
                reply(output, 403, "{}");
                return;
            }
            touchAgent(client.getInetAddress().getHostAddress(), headers.get("x-winanvm-agent-version"));
            JSONObject next = nextTask(client.getInetAddress().getHostAddress());
            reply(output, 200, next.toString());
            return;
        }
        if ("POST".equals(method) && path.equals("/queue")) {
            try {
                JSONObject requestJson = new JSONObject(new String(body, StandardCharsets.UTF_8));
                String id = queue(requestJson.optString("shell", "powershell"),
                    requestJson.optString("command", ""),
                    requestJson.optInt("timeout_seconds", 90));
                reply(output, 200, "{\"id\":\"" + id + "\"}");
            } catch (IllegalArgumentException | JSONException exception) {
                reply(output, 400, "{}");
            }
            return;
        }
        if ("POST".equals(method) && path.equals("/result")) {
            saveResult(body);
            reply(output, 200, "{}");
            return;
        }
        if ("GET".equals(method) && path.startsWith("/result/")) {
            JSONObject result = result(path.substring("/result/".length()));
            if (result == null) reply(output, 404, "{}");
            else reply(output, 200, result.toString());
            return;
        }
        reply(output, 404, "{}");
    }

    private JSONObject nextTask(String address) throws IOException {
        File[] files = tasks.listFiles((directory, name) -> name.endsWith(".json"));
        if (files == null) return new JSONObject();
        Arrays.sort(files, Comparator.comparing(File::getName));
        for (File file : files) {
            try {
                JSONObject task = new JSONObject(readText(file));
                String id = task.optString("id");
                if (TASK_ID.matcher(id).matches() && !new File(results, id + ".json").exists()) {
                    if (task.optString("shell").equals("launch") &&
                            !GuestDebugCommand.supportsLaunch(status().optString("agent_version"))) {
                        if (System.currentTimeMillis() - task.optLong("created_ms") < 60000) return new JSONObject();
                        JSONObject error = new JSONObject().put("id", id).put("exit_code", 1150)
                            .put("timed_out", false).put("stdout", "")
                            .put("stderr", "桌面启动需要 Agent 1.3 或更新版本；请在调试台自我更新 Agent。");
                        save(new File(results, id + ".json"), error);
                        continue;
                    }
                    JSONObject current = status();
                    current.put("task_id", id).put("task_shell", task.optString("shell"));
                    save(new File(state, "status.json"), current);
                    return task;
                }
            } catch (JSONException ignored) {
            }
        }
        return new JSONObject();
    }

    private void touchAgent(String address, String version) throws IOException {
        try {
            JSONObject value = status();
            value.put("last_seen", System.currentTimeMillis() / 1000.0).put("client", address);
            if (version != null && version.length() < 32) value.put("agent_version", version);
            save(new File(state, "status.json"), value);
        } catch (JSONException error) { throw new IOException(error); }
    }

    private static JSONObject cleanTelemetry(JSONObject input) throws JSONException {
        if (input.optInt("schema") != 1) throw new IllegalArgumentException("schema");
        JSONArray rows = input.getJSONArray("processes");
        if (rows.length() > 16) throw new IllegalArgumentException("process count");
        JSONObject output = new JSONObject().put("schema", 1);
        for (String key : new String[]{"guest_uptime_ms", "collect_ms", "process_count", "denied", "processors", "available_bytes"}) {
            long value = input.optLong(key, -1);
            if (value < 0) throw new IllegalArgumentException(key);
            output.put(key, value);
        }
        output.put("agent_version", input.optString("agent_version").substring(0,
            Math.min(32, input.optString("agent_version").length())));
        JSONArray clean = new JSONArray();
        for (int i = 0; i < rows.length(); i++) {
            JSONObject row = rows.getJSONObject(i), item = new JSONObject();
            String name = row.getString("name");
            if (name.length() > 260) throw new IllegalArgumentException("name");
            item.put("name", name.replaceAll("[\\p{Cntrl}]", " "));
            String arch = row.optString("arch", "unknown");
            item.put("arch", arch.matches("arm64|arm64ec|x64|x86") ? arch : "unknown");
            for (String key : new String[]{"pid", "parent", "threads", "cpu_one_core_x100", "cpu_total_x100", "cpu_ms",
                    "working_set_bytes", "private_bytes", "read_bytes", "write_bytes", "read_delta_bytes", "write_delta_bytes"}) {
                long value = row.optLong(key, -1);
                if (value < 0) throw new IllegalArgumentException(key);
                item.put(key, value);
            }
            for (String key : new String[]{"cpu_valid", "memory_valid", "io_valid"}) item.put(key, row.optBoolean(key));
            clean.put(item);
        }
        return output.put("processes", clean);
    }

    private void saveResult(byte[] body) throws IOException {
        try {
            JSONObject result = new JSONObject(new String(body, StandardCharsets.UTF_8));
            String id = result.optString("id");
            if (!TASK_ID.matcher(id).matches()) throw new IOException("无效任务编号");
            File[] matching = tasks.listFiles((directory, name) -> name.endsWith("-" + id + ".json"));
            if (matching == null || matching.length != 1) throw new IOException("任务不存在");
            File destination = new File(results, id + ".json");
            if (!destination.exists()) save(destination, result);
        } catch (JSONException exception) {
            throw new IOException(exception);
        }
    }

    private boolean authenticated(Map<String, String> headers) {
        return constantTimeEquals(headers.getOrDefault("authorization", ""), "Bearer " + token);
    }

    private static boolean constantTimeEquals(String first, String second) {
        if (first == null || second == null) return false;
        return MessageDigest.isEqual(first.getBytes(StandardCharsets.UTF_8),
            second.getBytes(StandardCharsets.UTF_8));
    }

    private static void reply(OutputStream output, int code, String text) throws IOException {
        byte[] body = text.getBytes(StandardCharsets.UTF_8);
        String contentType = text.startsWith("{") ? "application/json" : "text/plain";
        reply(output, code, body, contentType);
    }

    private static void reply(OutputStream output, int code, byte[] body, String contentType)
            throws IOException {
        String header = "HTTP/1.1 " + code + " " + reason(code) + "\r\n" +
            "Content-Type: " + contentType + "; charset=utf-8\r\n" +
            "Content-Length: " + body.length + "\r\n" +
            "Connection: close\r\n\r\n";
        output.write(header.getBytes(StandardCharsets.US_ASCII));
        output.write(body);
        output.flush();
    }

    private static String reason(int code) {
        switch (code) {
            case 200: return "OK";
            case 400: return "Bad Request";
            case 403: return "Forbidden";
            case 404: return "Not Found";
            case 413: return "Payload Too Large";
            default: return "Error";
        }
    }

    private static String readLine(InputStream input) throws IOException {
        ByteArrayOutputStream line = new ByteArrayOutputStream();
        int value;
        while ((value = input.read()) != -1) {
            if (value == '\n') break;
            if (value != '\r') line.write(value);
        }
        if (value == -1 && line.size() == 0) return null;
        return new String(line.toByteArray(), StandardCharsets.UTF_8);
    }

    private static byte[] readExactly(InputStream input, int length) throws IOException {
        byte[] result = new byte[length];
        int offset = 0;
        while (offset < length) {
            int count = input.read(result, offset, length - offset);
            if (count < 0) throw new IOException("请求体不完整");
            offset += count;
        }
        return result;
    }

    private static byte[] readAll(InputStream input) throws IOException {
        ByteArrayOutputStream result = new ByteArrayOutputStream();
        byte[] buffer = new byte[8192];
        int count;
        while ((count = input.read(buffer)) >= 0) result.write(buffer, 0, count);
        return result.toByteArray();
    }

    private static String readText(File file) throws IOException {
        try (InputStream input = new FileInputStream(file)) {
            return new String(readAll(input), StandardCharsets.UTF_8);
        }
    }

    private static void writeText(File file, String value) throws IOException {
        try (FileOutputStream output = new FileOutputStream(file)) {
            output.write(value.getBytes(StandardCharsets.UTF_8));
            output.getFD().sync();
        }
    }

    private static void save(File destination, JSONObject value) throws IOException {
        File temporary = new File(destination.getParentFile(), destination.getName() + ".tmp");
        writeText(temporary, value.toString());
        if (!temporary.renameTo(destination)) {
            if (destination.exists() && !destination.delete()) throw new IOException("无法替换调试文件");
            if (!temporary.renameTo(destination)) throw new IOException("无法保存调试文件");
        }
    }
}
