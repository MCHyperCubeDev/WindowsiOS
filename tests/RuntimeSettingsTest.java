package org.windowsios.android;

public final class RuntimeSettingsTest {
    public static void main(String[] arguments) {
        for (int count = 4; count <= 8; count++) {
            assert CoreCount.parse(" " + count + " ", 8) == count;
        }
        assert CoreCount.maximum(16) == 8;
        assert CoreCount.maximum(6) == 6;
        for (String text : new String[]{"", "0", "-1", "3", "9", "4.5", "abc", "2147483648"}) {
            try {
                CoreCount.parse(text, 8);
                throw new AssertionError("Accepted invalid cores: " + text);
            } catch (IllegalArgumentException expected) {}
        }
        try {
            CoreCount.parse("8", 6);
            throw new AssertionError("Accepted more cores than online");
        } catch (IllegalArgumentException expected) {}
        assert HardwareInfo.value(null, "fallback").equals("fallback");
        assert HardwareInfo.value("unknown", "fallback").equals("fallback");
        assert HardwareInfo.value("\u0000\n", "fallback").equals("fallback");
        assert HardwareInfo.value(" SM8650 ", "fallback").equals("SM8650");
        assert HardwareInfo.value(new String(new char[200]).replace('\0', 'A'), "fallback").length() == 95;
        assert HardwareInfo.processorName("SM8650", "Qualcomm", "qcom")
            .equals("Qualcomm Snapdragon(R) 8 Gen 3");
        assert HardwareInfo.processorName("SM8650-AB", "Qualcomm", "qcom")
            .equals("Qualcomm Snapdragon(R) 8 Gen 3");
        assert HardwareInfo.processorName("MT6989", "MediaTek", "mt6989")
            .equals("MediaTek Dimensity 9300");
        assert HardwareInfo.processorName("Tensor G3", "Google", "zuma")
            .equals("Google Tensor G3");
        assert HardwareInfo.processorName(null, null, "qcom")
            .equals("qcom");
        for (long size : new long[]{1024, 1536, 4096, 6144, 12288, 2147483648L})
            assert MemorySize.parse(" " + size + " ") == size;
        for (String text : new String[]{"", "0", "1023", "-1024", "+1024", "1.5", "abc", "8796093022208", "9223372036854775808"}) {
            try { MemorySize.parse(text); throw new AssertionError("Invalid RAM accepted: " + text); }
            catch (IllegalArgumentException expected) {}
        }
        FramePacer pacer = new FramePacer(0);
        for (int size : new int[]{256, 257, 511, 512, 513, 768, 1024, 1536, 2048})
            assert JitSize.parse(" " + size + " ") == size;
        for (String text : new String[]{"", "0", "255", "2049", "-1", "+512", "512.5", "abc", "2147483648"}) {
            try { JitSize.parse(text); throw new AssertionError("Invalid JIT size accepted: " + text); }
            catch (IllegalArgumentException expected) {}
        }
        assert GpuProtocol.EXTRA.equals("gpuProtocol");
        assert GpuProtocol.DEFAULT.equals("neptune");
        assert GpuProtocol.parse(null).equals("neptune");
        assert GpuProtocol.parse("neptune").equals("neptune");
        assert GpuProtocol.parse("venus").equals("venus");
        assert GpuProtocol.label(null).equals("UTM / Neptune");
        assert GpuProtocol.label("neptune").equals("UTM / Neptune");
        assert GpuProtocol.label("venus").equals("DroidVM / Venus");
        for (String text : new String[]{"", " ", "Venus", "VENUS", "Neptune", "venus ", " neptune",
                "virgl", "venus\nneptune", "venus\u0000", "auto", "default"}) {
            try { GpuProtocol.parse(text); throw new AssertionError("Invalid GPU protocol accepted: " + text); }
            catch (IllegalArgumentException expected) {}
            try { GpuProtocol.label(text); throw new AssertionError("Invalid GPU protocol labelled: " + text); }
            catch (IllegalArgumentException expected) {}
        }
        assert FramePacer.REFRESH_RATE_HZ == 120;
        long period = 1_000_000_000L / 120;
        assert pacer.delay(2_000_000L) == period - 2_000_000L;
        assert pacer.delay(period + 4_000_000L) == period - 4_000_000L;
        assert pacer.delay(1_000_000_000L) == 0;
        assert pacer.delay(1_000_000_000L) == period;
        pacer.reset(2_000_000_000L);
        assert pacer.delay(2_002_000_000L) == period - 2_000_000L;
        System.out.println("PASS: runtime settings, strict GPU protocols, hardware strings and 120 Hz pacing");
    }
}
