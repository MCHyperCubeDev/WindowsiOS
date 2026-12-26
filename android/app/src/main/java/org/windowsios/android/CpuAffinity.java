package org.windowsios.android;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.BitSet;
import java.util.List;

/** Host CPU numbers, independent of guest topology and CPU model names. */
public final class CpuAffinity {
    public static final int CPU_SETSIZE = 1024;
    private CpuAffinity() { }

    public static final class Core {
        public final int id, capacity;
        public final long maxFrequencyKhz;
        public final boolean online;
        Core(int id, int capacity, long maxFrequencyKhz, boolean online) {
            this.id = id; this.capacity = capacity;
            this.maxFrequencyKhz = maxFrequencyKhz; this.online = online;
        }
    }

    /** Empty, null and "auto" select the system's automatic scheduling. */
    public static int[] parse(String cpulist) {
        if (cpulist == null || cpulist.trim().isEmpty() || cpulist.trim().equals("auto"))
            return new int[0];
        BitSet set = new BitSet(CPU_SETSIZE);
        for (String part : cpulist.split(",", -1)) {
            String[] range = part.split("-", -1);
            if (range.length > 2) throw new IllegalArgumentException("Expected CPU list such as 0,2-4");
            int first = number(range[0]), last = range.length == 1 ? first : number(range[1]);
            if (last < first) throw new IllegalArgumentException("Descending CPU range");
            set.set(first, last + 1);
        }
        int[] result = new int[set.cardinality()];
        int index = 0;
        for (int cpu = set.nextSetBit(0); cpu >= 0; cpu = set.nextSetBit(cpu + 1)) result[index++] = cpu;
        return result;
    }

    private static int number(String value) {
        // Bound before parsing, including arbitrarily long decimal input.
        if (value.isEmpty()) throw new IllegalArgumentException("Empty CPU number");
        long result = 0;
        for (int i = 0; i < value.length(); i++) {
            char digit = value.charAt(i);
            if (digit < '0' || digit > '9') throw new IllegalArgumentException("Expected ASCII CPU number");
            result = result * 10 + digit - '0';
            if (result >= CPU_SETSIZE) throw new IllegalArgumentException("CPU must be 0..1023");
        }
        return (int) result;
    }

    public static String normalized(String cpulist) { return format(parse(cpulist)); }

    /** Canonical form uses individual sorted CPU numbers (no ranges). */
    public static String format(int[] cpus) {
        if (cpus == null) throw new IllegalArgumentException("CPU array required");
        BitSet set = new BitSet(CPU_SETSIZE);
        for (int cpu : cpus) {
            if (cpu < 0 || cpu >= CPU_SETSIZE) throw new IllegalArgumentException("CPU must be 0..1023");
            set.set(cpu);
        }
        StringBuilder result = new StringBuilder();
        for (int cpu = set.nextSetBit(0); cpu >= 0; cpu = set.nextSetBit(cpu + 1)) {
            if (result.length() != 0) result.append(',');
            result.append(cpu);
        }
        return result.toString();
    }

    /** Read-only sysfs discovery; missing attributes have value -1. No root invocation. */
    public static List<Core> discover() { return discover(new File("/sys/devices/system/cpu")); }

    static List<Core> discover(File root) {
        List<Core> result = new ArrayList<>();
        int[] online;
        try { online = parse(read(new File(root, "online"))); }
        catch (IOException | IllegalArgumentException exception) { return result; }
        for (int id : online) {
            File cpu = new File(root, "cpu" + id);
            long capacity = attribute(new File(cpu, "cpu_capacity"));
            result.add(new Core(id, capacity >= 0 && capacity <= Integer.MAX_VALUE ? (int) capacity : -1,
                attribute(new File(cpu, "cpufreq/cpuinfo_max_freq")), true));
        }
        return result;
    }

    private static long attribute(File file) {
        try {
            String text = read(file);
            if (!text.matches("[0-9]+")) return -1;
            return Long.parseLong(text);
        } catch (IOException | NumberFormatException exception) { return -1; }
    }
    private static String read(File file) throws IOException {
        return new String(Files.readAllBytes(file.toPath()), StandardCharsets.US_ASCII).trim();
    }
}
