package org.windowsios.android;

import java.util.Locale;

final class HardwareInfo {
    static String value(String source, String fallback) {
        if (source == null) return fallback;
        StringBuilder result = new StringBuilder();
        for (int index = 0; index < source.length() && result.length() < 95; index++) {
            char character = source.charAt(index);
            result.append(character >= 32 && character <= 126 ? character : ' ');
        }
        String text = result.toString().trim();
        return text.isEmpty() || text.equalsIgnoreCase("unknown") ? fallback : text;
    }

    static String processorName(String socModel, String socManufacturer, String hardware) {
        String model = value(socModel, null);
        String manufacturer = value(socManufacturer, null);
        String fallback = value(hardware, "ARM64 Processor");
        if (model == null) return fallback;

        String code = model.toUpperCase(Locale.ROOT).replace(" ", "");
        String marketing = null;
        if (code.startsWith("SM8750")) {
            marketing = "Qualcomm Snapdragon 8 Elite";
        } else if (code.startsWith("SM8650")) {
            marketing = "Qualcomm Snapdragon 8 Gen 3";
        } else if (code.startsWith("SM8550")) {
            marketing = "Qualcomm Snapdragon 8 Gen 2";
        } else if (code.startsWith("SM8475")) {
            marketing = "Qualcomm Snapdragon 8+ Gen 1";
        } else if (code.startsWith("SM8450")) {
            marketing = "Qualcomm Snapdragon 8 Gen 1";
        } else if (code.startsWith("SM8350")) {
            marketing = "Qualcomm Snapdragon 888";
        } else if (code.startsWith("SM8250")) {
            marketing = "Qualcomm Snapdragon 865";
        } else if (code.startsWith("SM8150")) {
            marketing = "Qualcomm Snapdragon 855";
        } else if (code.startsWith("SM7675")) {
            marketing = "Qualcomm Snapdragon 7+ Gen 3";
        } else if (code.startsWith("SM7550")) {
            marketing = "Qualcomm Snapdragon 7 Gen 3";
        } else if (code.startsWith("SM7435")) {
            marketing = "Qualcomm Snapdragon 7s Gen 2";
        } else if (code.startsWith("SM7450")) {
            marketing = "Qualcomm Snapdragon 7 Gen 1";
        } else if (code.startsWith("SM7325")) {
            marketing = "Qualcomm Snapdragon 778G";
        } else if (code.startsWith("SM6375")) {
            marketing = "Qualcomm Snapdragon 695";
        } else if (code.startsWith("SM7250")) {
            marketing = "Qualcomm Snapdragon 765G";
        } else if (code.startsWith("SM7150")) {
            marketing = "Qualcomm Snapdragon 730";
        } else if (code.startsWith("SM7125")) {
            marketing = "Qualcomm Snapdragon 720G";
        } else if (code.startsWith("MT6989")) {
            marketing = "MediaTek Dimensity 9300";
        } else if (code.startsWith("MT6985")) {
            marketing = "MediaTek Dimensity 9200";
        } else if (code.startsWith("MT6983")) {
            marketing = "MediaTek Dimensity 9000";
        } else if (code.startsWith("MT6897")) {
            marketing = "MediaTek Dimensity 8300";
        } else if (code.startsWith("MT6895")) {
            marketing = "MediaTek Dimensity 8100";
        } else if (code.startsWith("MT6893")) {
            marketing = "MediaTek Dimensity 1200";
        } else if (code.startsWith("MT6877")) {
            marketing = "MediaTek Dimensity 900";
        }
        if (marketing != null) {
            String snapdragonPrefix = "Qualcomm Snapdragon ";
            if (marketing.startsWith(snapdragonPrefix)) {
                marketing = "Qualcomm Snapdragon(R) " + marketing.substring(snapdragonPrefix.length());
            }
            return value(marketing, fallback);
        }
        if (manufacturer == null ||
            model.regionMatches(true, 0, manufacturer, 0, manufacturer.length())) {
            return value(model, fallback);
        }
        return value(manufacturer + " " + model, fallback);
    }
}
