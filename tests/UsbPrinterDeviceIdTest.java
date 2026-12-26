package org.windowsios.android;

import java.nio.charset.StandardCharsets;

public final class UsbPrinterDeviceIdTest {
    private static String checkId(String manufacturer, String model) {
        byte[] id = UsbPrinterSession.compatibilityDeviceId(manufacturer, model);
        int declared = (id[0] & 0xff) << 8 | (id[1] & 0xff);
        if (declared != id.length) throw new AssertionError("IEEE 1284 length includes its two-byte header");
        String text = new String(id, 2, id.length - 2, StandardCharsets.US_ASCII);
        if (text.indexOf('\0') >= 0) throw new AssertionError("Device ID has no added NUL byte");
        if (text.contains("CMD:")) throw new AssertionError("Unknown printer languages must not be invented");
        return text;
    }

    public static void main(String[] args) {
        String brother = checkId("Brother", "DCP-T426W");
        if (!brother.startsWith("MFG:Brother;MDL:DCP-T426W;"))
            throw new AssertionError("Manufacturer and model remain available for driver matching");
        if (!checkId(null, null).startsWith("MFG:USB;MDL:USB Printer;"))
            throw new AssertionError("Missing USB strings use valid device ID fields");
        checkId("Brother", new String(new char[400]).replace('\0', 'A'));
        System.out.println("PASS: IEEE 1284 fallback lengths, identity and honest printer capabilities");
    }
}
