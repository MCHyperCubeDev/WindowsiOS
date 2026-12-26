package org.windowsios.android;

import java.io.IOException;
import java.nio.charset.StandardCharsets;

/** DroidVM crosvm VmRequest/VmResponse JSON, one complete Unix SEQPACKET per message. */
final class CrosvmControlProtocol {
    static byte[] request(String command) {
        if (!"Powerbtn".equals(command) && !"Exit".equals(command) &&
            !"SuspendVcpus".equals(command) && !"ResumeVcpus".equals(command))
            throw new IllegalArgumentException("Unsupported crosvm control command");
        return ("\"" + command + "\"").getBytes(StandardCharsets.UTF_8);
    }
    static void checkResponse(byte[] packet, int count) throws IOException {
        if (packet == null || count < 1 || count > packet.length || count > 4096)
            throw new IOException("Invalid crosvm control packet size");
        if (!"\"Ok\"".equals(new String(packet, 0, count, StandardCharsets.UTF_8)))
            throw new IOException("crosvm control request failed");
    }
}
