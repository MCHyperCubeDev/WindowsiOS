package org.windowsios.android;

import android.os.SystemClock;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.nio.charset.StandardCharsets;
import java.util.HashSet;
import java.util.Set;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

/** Service-owned P0 endpoint, deliberately independent from debug HTTP request processing. */
final class FusionBridge implements AutoCloseable {
    static final int PORT = 8770;
    private final SecureRandom random = new SecureRandom();
    private final Set<Socket> clients = new HashSet<>();
    private final ThreadPoolExecutor workers = new ThreadPoolExecutor(2, 2, 0, TimeUnit.SECONDS,
        new ArrayBlockingQueue<>(2), runnable -> new Thread(runnable, "Fusion-client"));
    private ServerSocket server;
    private boolean enabled, probePending, closed;
    private String ticket;
    private long ticketDeadline, lastSeen;
    private JSONObject report, probeReport;
    private String agentVersion = "";

    synchronized void start() throws IOException {
        if (server != null || closed) return;
        server = new ServerSocket();
        try {
            server.setReuseAddress(true);
            server.bind(new InetSocketAddress(InetAddress.getByName("127.0.0.1"), PORT));
        } catch (IOException error) {
            server.close(); server = null; throw error;
        }
        ServerSocket listener = server;
        new Thread(() -> accept(listener), "Fusion-listener").start();
    }

    synchronized void enabled(boolean value) {
        enabled = value;
        if (!value) {
            probePending = false; ticket = null; report = null; probeReport = null; lastSeen = 0;
            for (Socket client : clients) try { client.close(); } catch (IOException ignored) {}
        }
    }

    synchronized void requestProbe() {
        if (!enabled || closed || server == null) throw new IllegalStateException("先启用融合诊断");
        probePending = true;
    }

    synchronized JSONObject bootstrap() throws JSONException {
        JSONObject value = new JSONObject().put("enabled", enabled && !closed && server != null ? 1 : 0);
        if (!enabled || closed || server == null) return value;
        byte[] bytes = new byte[32]; random.nextBytes(bytes);
        StringBuilder hex = new StringBuilder(64);
        for (byte item : bytes) hex.append(String.format(java.util.Locale.ROOT, "%02x", item & 255));
        ticket = hex.toString(); ticketDeadline = SystemClock.elapsedRealtime() + 30000;
        return value.put("host", "10.0.2.2").put("port", PORT).put("token", ticket)
            .put("protocolVersion", 1).put("probe", probePending ? 1 : 0);
    }

    synchronized JSONObject status() {
        try {
            long age = lastSeen == 0 ? -1 : SystemClock.elapsedRealtime() - lastSeen;
            String state = !enabled ? "disabled" : age < 0 || age > 20000 ? "agent_offline" :
                !report.optString("state").isEmpty() ? report.optString("state") :
                !report.optBoolean("captureSupported") ? "capture_unavailable" :
                probeReport == null ? "probe_required" :
                probeReport.optBoolean("captureVerified") ? "probe_passed" : "probe_failed";
            JSONObject value = new JSONObject().put("phase", "P0").put("enabled", enabled)
                .put("ready", false).put("state", state).put("agentVersion", agentVersion)
                .put("lastSeenAgeMs", age).put("probePending", probePending)
                .put("windowStreamingImplemented", false);
            if (report != null) value.put("report", new JSONObject(report.toString()));
            if (probeReport != null) value.put("probe", new JSONObject(probeReport.toString()));
            return value;
        } catch (JSONException error) { throw new IllegalStateException(error); }
    }

    private void accept(ServerSocket listener) {
        for (;;) {
            Socket client = null;
            try {
                client = listener.accept();
                client.setSoTimeout(10000);
                synchronized (this) {
                    if (closed) { client.close(); return; }
                    clients.add(client);
                }
                Socket accepted = client;
                workers.execute(() -> handle(accepted));
            } catch (IOException | java.util.concurrent.RejectedExecutionException error) {
                if (client != null) {
                    synchronized (this) { clients.remove(client); }
                    try { client.close(); } catch (IOException ignored) {}
                }
                if (listener.isClosed()) return;
            }
        }
    }

    private void handle(Socket client) {
        try (Socket ignored = client;
             DataInputStream input = new DataInputStream(client.getInputStream());
             DataOutputStream output = new DataOutputStream(client.getOutputStream())) {
            JSONObject hello = new JSONObject(FusionProtocol.read(input));
            String version;
            synchronized (this) {
                String supplied = hello.optString("token");
                if (!enabled || closed || ticket == null || SystemClock.elapsedRealtime() > ticketDeadline ||
                    hello.optInt("protocolVersion") != 1 || !"HELLO".equals(hello.optString("type")) ||
                    !MessageDigest.isEqual(ticket.getBytes(StandardCharsets.US_ASCII), supplied.getBytes(StandardCharsets.UTF_8)))
                    throw new IOException("Fusion authentication failed");
                ticket = null;
                version = hello.getString("agentVersion");
                if (version.length() > 32) throw new IOException("Invalid agent version");
            }
            JSONObject next = new JSONObject(FusionProtocol.read(input));
            validate(next);
            synchronized (this) {
                if (!enabled || closed) return;
                if (report != null && (report.optInt("sessionId") != next.optInt("sessionId") ||
                    !report.optString("serviceEpoch").equals(next.optString("serviceEpoch")) ||
                    !agentVersion.equals(version) || !next.optString("state").isEmpty())) probeReport = null;
                report = next; agentVersion = version; lastSeen = SystemClock.elapsedRealtime();
                if (next.optBoolean("probePerformed")) { probeReport = next; probePending = false; }
            }
            FusionProtocol.write(output, "{\"protocolVersion\":1,\"type\":\"ACK\",\"accepted\":true}");
        } catch (IOException | JSONException | IllegalArgumentException ignored) {
            // Malformed/unauthenticated peers never replace the last accepted capability report.
        } finally { synchronized (this) { clients.remove(client); } }
    }

    static void validate(JSONObject report) throws JSONException {
        if (report.getInt("protocolVersion") != 1 || !"CAPABILITIES".equals(report.getString("type")))
            throw new IllegalArgumentException("Unexpected fusion report");
        if ("no_user_session".equals(report.optString("state")) || "session_error".equals(report.optString("state"))) return;
        if (report.getInt("sessionId") <= 0) throw new IllegalArgumentException("Invalid session");
        report.getBoolean("captureSupported");
        report.getBoolean("captureVerified");
        report.getBoolean("probePerformed");
        JSONArray windows = report.getJSONArray("windows");
        if (windows.length() > 128 || report.getInt("windowCount") != windows.length())
            throw new IllegalArgumentException("Invalid window count");
        for (int i = 0; i < windows.length(); i++) {
            JSONObject window = windows.getJSONObject(i);
            if (window.getString("title").length() > 1024 || window.getLong("pid") <= 0 ||
                window.getInt("probeIndex") != i) throw new IllegalArgumentException("Invalid window metadata");
            JSONArray bounds = window.getJSONArray("bounds");
            if (bounds.length() != 4) throw new IllegalArgumentException("Invalid bounds");
            long left = bounds.getLong(0), top = bounds.getLong(1), right = bounds.getLong(2), bottom = bounds.getLong(3);
            if (left < -32768 || top < -32768 || right > 65536 || bottom > 65536 ||
                right <= left || bottom <= top || right - left > 65536 || bottom - top > 65536)
                throw new IllegalArgumentException("Invalid geometry");
        }
        if (report.getBoolean("captureVerified") && (!report.getBoolean("probePerformed") ||
            !report.getBoolean("captureSupported") || report.getInt("probeFrames") < 4 ||
            report.getInt("redFrames") < 2 || report.getInt("greenFrames") < 2 ||
            report.getInt("captureHresult") != 0)) throw new IllegalArgumentException("Unproven capture");
    }

    @Override public synchronized void close() {
        closed = true; enabled(false);
        if (server != null) try { server.close(); } catch (IOException ignored) {}
        server = null;
        workers.shutdownNow();
    }
}
