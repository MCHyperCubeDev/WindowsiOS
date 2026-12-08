package org.windowsios.android;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;

/** P0 control framing; pixel streams will have their own bounded connection. */
final class FusionProtocol {
    static final int MAX_PACKET = 256 * 1024;

    static String read(DataInputStream input) throws IOException {
        int size = input.readInt();
        if (size < 1 || size > MAX_PACKET) throw new IOException("Invalid fusion packet length");
        byte[] body = new byte[size];
        input.readFully(body);
        return StandardCharsets.UTF_8.newDecoder().onMalformedInput(CodingErrorAction.REPORT)
            .onUnmappableCharacter(CodingErrorAction.REPORT).decode(ByteBuffer.wrap(body)).toString();
    }

    static void write(DataOutputStream output, String body) throws IOException {
        byte[] bytes = body.getBytes(StandardCharsets.UTF_8);
        if (bytes.length < 1 || bytes.length > MAX_PACKET) throw new IOException("Invalid fusion packet length");
        output.writeInt(bytes.length);
        output.write(bytes);
        output.flush();
    }
}
