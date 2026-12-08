package org.windowsios.android;

import java.io.IOException;
import java.nio.charset.StandardCharsets;

public final class CrosvmControlProtocolTest {
    public static void main(String[] args) throws Exception {
        for (String name : new String[]{"Powerbtn", "Exit", "SuspendVcpus", "ResumeVcpus"})
            assert new String(CrosvmControlProtocol.request(name), StandardCharsets.UTF_8).equals("\"" + name + "\"");
        byte[] okay = "\"Ok\"".getBytes(StandardCharsets.UTF_8);
        CrosvmControlProtocol.checkResponse(okay, okay.length);
        for (String wrong : new String[]{"", "Ok", "\"Ok\"\n", "\"Error\"", "{\"return\":{}}", "\"Ok\"\"Ok\""}) {
            try { byte[] packet = wrong.getBytes(StandardCharsets.UTF_8);
                CrosvmControlProtocol.checkResponse(packet, packet.length); throw new AssertionError(wrong);
            } catch (IOException expected) { }
        }
        for (String wrong : new String[]{"system_powerdown", "qmp_capabilities", "stop", "run", "Powerbtn\n", "\"Exit\""}) {
            try { CrosvmControlProtocol.request(wrong); throw new AssertionError(wrong); }
            catch (IllegalArgumentException expected) { }
        }
        try { CrosvmControlProtocol.checkResponse(new byte[4097], 4097); throw new AssertionError(); }
        catch (IOException expected) { }
        System.out.println("PASS: crosvm SEQPACKET control request and response framing");
    }
}
