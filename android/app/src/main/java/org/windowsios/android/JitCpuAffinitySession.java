package org.windowsios.android;

import android.os.Process;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;

/** Per-VM opt-in controller. It never changes cpusets, CPU frequency or other processes. */
final class JitCpuAffinitySession implements AutoCloseable {
    private final File helper;
    private final String selected;
    private final AtomicBoolean closed = new AtomicBoolean();
    private final Thread worker;
    private volatile String status;

    JitCpuAffinitySession(File helper, String cpus) {
        this.helper = helper;
        selected = CpuAffinity.normalized(cpus);
        status = selected.isEmpty() ? "JIT CPU：自动选核" : "JIT CPU：请求 Root，目标 CPU " + selected;
        worker = new Thread(this::run, "JIT-root-affinity");
    }
    void start() { if (!selected.isEmpty()) worker.start(); }
    String status() { return status; }
    private void run() {
        final int pid = Process.myPid(), uid = Process.myUid();
        long start = RootCpuAffinity.readStartTicks(pid);
        if (start <= 0) { status = "JIT CPU：读取 VM 进程标识失败，保留自动选核。"; return; }
        long[] applied = new long[0];
        try {
            while (!closed.get()) {
                long[] snapshot = VmNative.vcpuAffinityThreads();
                if (snapshot == null) throw new IOException("读取 vCPU 线程失败。");
                List<Integer> tids = new ArrayList<>(); List<Long> starts = new ArrayList<>();
                for (int index = 0; index + 1 < snapshot.length; index += 2) {
                    int tid = (int)snapshot[index];
                    if (tid <= 0) continue;
                    long threadStart = RootCpuAffinity.readThreadStartTicks(pid, tid);
                    if (threadStart <= 0) { snapshot[index] = snapshot[index + 1] = 0; continue; }
                    tids.add(tid); starts.add(threadStart);
                }
                if (!tids.isEmpty() && !Arrays.equals(applied, snapshot)) {
                    int[] ids = new int[tids.size()]; long[] times = new long[ids.length];
                    for (int i = 0; i < ids.length; i++) { ids[i] = tids.get(i); times[i] = starts.get(i); }
                    RootCpuAffinity.Result result = RootCpuAffinity.apply(helper, pid, uid, start,
                        ids, times, selected, 30000);
                    if (closed.get()) return;
                    if (!result.success) {
                        boolean stale = result.state == RootCpuAffinity.State.REJECTED &&
                            (result.output.contains(" errno=3 ") || result.output.contains(" errno=116 "));
                        if (stale && !Arrays.equals(snapshot, VmNative.vcpuAffinityThreads())) {
                            status = "JIT Root CPU：vCPU 生命周期已变化，等待新线程。";
                            Thread.sleep(1000);
                            continue;
                        }
                        status = "JIT Root CPU 设置未完整生效：\n" + result.output + "\n" + result.error
                            + "\n" + actual(pid, snapshot);
                        return; // Never loop su or keep retrying denied/clipped policies.
                    }
                    // Record only an unchanged publication; recreated threads will be
                    // applied in the next round using fresh /proc start times.
                    applied = snapshot.clone();
                }
                if (!tids.isEmpty()) status = "JIT Root CPU：目标 " + selected + "\n" + actual(pid, snapshot);
                else status = "JIT Root CPU：目标 " + selected + "；等待运行中的 vCPU（暂停时不应用）。";
                Thread.sleep(1000);
            }
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
        } catch (IOException | RuntimeException error) {
            status = "JIT Root CPU 设置结束：" + error.getMessage();
        }
    }
    private static String actual(int pid, long[] snapshot) {
        StringBuilder text = new StringBuilder();
        for (int index = 0; index + 1 < snapshot.length; index += 2) {
            int tid = (int)snapshot[index]; if (tid <= 0) continue;
            String allowed = "线程已退出/不可读";
            try (BufferedReader reader = new BufferedReader(new FileReader(
                    "/proc/" + pid + "/task/" + tid + "/status"))) {
                String line;
                while ((line = reader.readLine()) != null) {
                    if (line.startsWith("Cpus_allowed_list:")) { allowed = line.substring(line.indexOf(':') + 1).trim(); break; }
                }
            } catch (IOException ignored) { }
            text.append("vCPU ").append(index / 2).append(" / TID ").append(tid)
                .append("：CPU ").append(allowed).append('\n');
        }
        return text.toString().trim();
    }
    @Override public void close() { closed.set(true); worker.interrupt(); }
}
