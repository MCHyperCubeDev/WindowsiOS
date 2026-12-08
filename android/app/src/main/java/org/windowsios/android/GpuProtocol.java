package org.windowsios.android;

final class GpuProtocol {
    static final String EXTRA = "gpuProtocol";
    static final String DEFAULT = "neptune";

    static String parse(String value) {
        if (value == null) return DEFAULT;
        if ("venus".equals(value) || "neptune".equals(value)) return value;
        throw new IllegalArgumentException("GPU 协议必须为 venus 或 neptune。");
    }

    static String label(String value) {
        return "venus".equals(parse(value)) ? "DroidVM / Venus" : "UTM / Neptune";
    }
}
