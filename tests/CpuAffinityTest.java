package org.windowsios.android;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.List;

public final class CpuAffinityTest {
    private static void file(Path path, String text) throws Exception {
        Files.createDirectories(path.getParent());
        Files.write(path, text.getBytes(StandardCharsets.US_ASCII));
    }
    public static void main(String[] args) throws Exception {
        assert CpuAffinity.normalized(null).equals("");
        assert CpuAffinity.normalized(" ").equals("");
        assert CpuAffinity.normalized("auto").equals("");
        assert CpuAffinity.normalized("4,0,2-4,2").equals("0,2,3,4");
        assert Arrays.equals(CpuAffinity.parse("0,1023"), new int[]{0,1023});
        assert CpuAffinity.format(new int[]{4,0,4,2}).equals("0,2,4");
        for (String bad : new String[]{"-1", "1024", "0-1024", "2-0", "0,", ",0", "1,,2", "1 2", " 1", "1 ", "1;id", "+1", "1.0", "0--1", "99999999999999999999"}) {
            boolean rejected = false;
            try { CpuAffinity.parse(bad); } catch (IllegalArgumentException expected) { rejected = true; }
            assert rejected : bad;
        }
        assert CpuAffinity.parse("0-1023").length == 1024;
        Path root = Files.createTempDirectory("cpu-discovery-");
        try {
            file(root.resolve("online"), "0,2-3\n");
            file(root.resolve("cpu0/cpu_capacity"), "512\n");
            file(root.resolve("cpu0/cpufreq/cpuinfo_max_freq"), "1800000\n");
            file(root.resolve("cpu2/cpu_capacity"), "garbage\n");
            List<CpuAffinity.Core> cores = CpuAffinity.discover(root.toFile());
            assert cores.size() == 3 && cores.get(0).id == 0 && cores.get(1).id == 2;
            assert cores.get(0).online && cores.get(0).capacity == 512 && cores.get(0).maxFrequencyKhz == 1800000;
            assert cores.get(1).capacity == -1 && cores.get(1).maxFrequencyKhz == -1;
            file(root.resolve("online"), "0,2048");
            assert CpuAffinity.discover(root.toFile()).isEmpty();
        } finally {
            try (java.util.stream.Stream<Path> paths = Files.walk(root)) {
                for (Path path : (Iterable<Path>)paths.sorted(java.util.Comparator.reverseOrder())::iterator)
                    Files.delete(path);
            }
        }
        StringBuilder stat = new StringBuilder("123 (name ) with spaces)) S");
        for (int field = 4; field <= 21; field++) stat.append(" 0");
        stat.append(" 987654 0 0\n");
        assert RootCpuAffinity.parseStartTicks(stat.toString()) == 987654;
        assert RootCpuAffinity.parseStartTicks("123 (bad) S 0") == -1;
        assert RootCpuAffinity.readStartTicks(-1) == -1;
        assert RootCpuAffinity.readThreadStartTicks(1, -1) == -1;
        System.out.println("PASS: strict CPU lists, normalization, read-only sysfs discovery and robust proc stat parsing");
    }
}
