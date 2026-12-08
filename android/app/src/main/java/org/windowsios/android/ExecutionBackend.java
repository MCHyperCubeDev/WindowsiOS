package org.windowsios.android;

final class ExecutionBackend {
    static final String EXTRA = "executionBackend";
    static final String JIT = "jit", GUNYAH = "gunyah";
    static String parse(String value) {
        if (value == null) return JIT;
        if (JIT.equals(value) || GUNYAH.equals(value)) return value;
        throw new IllegalArgumentException("执行后端必须为 JIT 或 Gunyah。");
    }
    static String label(String value) {
        return GUNYAH.equals(parse(value)) ? "crosvm / Gunyah（Root · 实验）" : "JIT（默认）";
    }
}
