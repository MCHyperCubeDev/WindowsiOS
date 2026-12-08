package org.windowsios.android;

import java.nio.charset.StandardCharsets;
import java.util.UUID;

/** A single in-memory value. Epoch/revision prevent echoes and stale reconnect uploads. */
final class ClipboardState {
    static final int MAX_BYTES = 65536;
    final String epoch = UUID.randomUUID().toString();
    private int revision;
    private String text;
    private boolean active, fromGuest;
    private long lastActive;

    static final class Snapshot {
        final String epoch, text;
        final int revision;
        final boolean enabled, fromGuest, accepted;
        Snapshot(String epoch, int revision, String text, boolean enabled, boolean fromGuest, boolean accepted) {
            this.epoch = epoch; this.revision = revision; this.text = text; this.enabled = enabled;
            this.fromGuest = fromGuest; this.accepted = accepted;
        }
    }

    static String normalize(String value) {
        if (value.indexOf('\0') >= 0) throw new IllegalArgumentException("Clipboard contains NUL");
        value = value.replace("\r\n", "\n").replace('\r', '\n');
        if (value.getBytes(StandardCharsets.UTF_8).length > MAX_BYTES)
            throw new IllegalArgumentException("Clipboard text exceeds 64 KiB");
        return value;
    }

    synchronized void active(boolean value, long now) { active = value; if (value) lastActive = now; }
    private boolean active(long now) { return active && now >= lastActive && now - lastActive < 3000; }

    synchronized void host(String value) {
        value = normalize(value);
        if (!value.equals(text)) { text = value; revision++; fromGuest = false; }
    }

    synchronized Snapshot snapshot(long now) {
        return new Snapshot(epoch, revision, text, active(now), fromGuest, false);
    }

    synchronized Snapshot exchange(String previousEpoch, int previousRevision, String incoming, long now) {
        boolean enabled = active(now), accepted = false;
        if (incoming != null) incoming = normalize(incoming);
        if (enabled && incoming != null && epoch.equals(previousEpoch) && revision == previousRevision) {
            if (!incoming.equals(text)) { text = incoming; revision++; fromGuest = true; }
            accepted = true;
        }
        return new Snapshot(epoch, revision, enabled ? text : null, enabled, fromGuest, accepted);
    }
}
