package org.windowsios.android;

import java.io.BufferedWriter;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;

/** Bounded diagnostics only; never stores guest RAM or executable code. */
final class VmPerformanceLog implements AutoCloseable {
    static final long LIMIT = 2L << 20;
    private final File directory;
    private final long limit;
    private final Map<String, Long> values = new HashMap<>();
    private BufferedWriter writer;
    private long bytes, samples, readySamples, elapsed, lastReady, costUs;
    private boolean closed;
    private String guestSummary;
    private long guestAt;

    VmPerformanceLog(File directory) throws IOException { this(directory, LIMIT); }

    VmPerformanceLog(File directory, long limit) throws IOException {
        this.directory = directory;
        this.limit = limit;
        if (limit < 128) throw new IllegalArgumentException("Invalid log limit");
        Files.createDirectories(directory.toPath());
        rotate();
    }

    private void rotate() throws IOException {
        if (writer != null) writer.close();
        File current = new File(directory, "performance.txt");
        if (current.exists()) Files.move(current.toPath(), new File(directory, "performance-previous.txt").toPath(),
            StandardCopyOption.REPLACE_EXISTING);
        writer = Files.newBufferedWriter(current.toPath(), StandardCharsets.UTF_8);
        bytes = 0;
    }

    private void writeRow(String row) throws IOException {
        if (closed) throw new IOException("Performance log closed");
        byte[] encoded = (row + "\n").getBytes(StandardCharsets.UTF_8);
        if (encoded.length > limit) throw new IOException("Performance row too large");
        if (bytes + encoded.length > limit) rotate();
        writer.write(row);
        writer.write('\n');
        bytes += encoded.length;
    }

    synchronized void append(String row) throws IOException {
        writeRow(row);
        samples++;
        Map<String, Long> sample = new HashMap<>();
        for (String field : row.trim().split("\\s+")) {
            int at = field.indexOf('=');
            if (at <= 0) continue;
            try { sample.put(field.substring(0, at), Long.parseLong(field.substring(at + 1))); }
            catch (NumberFormatException ignored) {}
        }
        elapsed = sample.getOrDefault("elapsed_ms", elapsed);
        costUs += sample.getOrDefault("sampler_us", 0L);
        if (sample.getOrDefault("ready", 0L) == 1) {
            readySamples++;
            lastReady = elapsed;
            values.putAll(sample);
        }
        if (samples % 10 == 0) flush();
    }

    synchronized void guest(long session, long time, int phase, String json, String text) throws IOException {
        writeRow("guest_session_ms=" + session + " guest_elapsed_ms=" + time + " phase=" + phase + " guest_json=" + json);
        guestSummary = text;
        guestAt = time;
    }

    private long value(String key) { return values.getOrDefault(key, 0L); }

    synchronized String summary() {
        StringBuilder text = new StringBuilder(String.format(Locale.ROOT,
            "自动采样：每秒一次%s\n观测 %.1f 秒，%d 次采样，有效 %d 次\n平均采样调用 %.3f ms（不含写报告）\n",
            closed ? "（已结束）" : "", elapsed / 1000.0, samples, readySamples,
            samples == 0 ? 0 : costUs / (samples * 1000.0)));
        if (readySamples == 0) return text.append("等待虚拟机初始化。\n").toString();
        appendGpu(text);
        text.append(String.format(Locale.ROOT,
            "最近有效数据距今 %.1f 秒\nJIT 使用 %.1f / %.1f MiB，已编译 %d 个块\n"
            + "编译累计 %.1f ms（各核相加）\nJIT 重置 %d 次，容量触顶请求 %d 次\n",
            (elapsed - lastReady) / 1000.0, value("jit_bytes") / 1048576.0,
            value("jit_capacity_bytes") / 1048576.0, value("jit_translations"),
            value("jit_ticks") / 24000.0, value("jit_flushes"), value("jit_full_requests")));
        /* Compile work per second and its peak: a stall that lines up with a spike here is
           the JIT rebuilding after a flush, not the guest doing work. */
        text.append(String.format(Locale.ROOT,
            "最近一秒编译 %d 块（%.1f ms），峰值 %d 块（%.1f ms）\n",
            value("jit_blocks_1s"), value("jit_ticks_1s") / 24000.0,
            value("jit_blocks_peak"), value("jit_ticks_peak") / 24000.0));
        if (value("jit_sampling") != 0) {
            long sampled = value("jit_sampled"), repeats = value("jit_sample_repeats");
            text.append(String.format(Locale.ROOT,
                "代码指纹：1/%d 抽样，%d 个块，未变代码复现 %d（%.1f%%）\n"
                + "重置后复现 %d，代码变化 %d，索引覆盖 %d\n"
                + "抽样复现的编译耗时 %.1f ms，其中重置后 %.1f ms\n指纹统计耗时 %.3f ms\n",
                value("jit_sample_stride"), sampled, repeats, sampled == 0 ? 0 : repeats * 100.0 / sampled,
                value("jit_sample_after_flush"), value("jit_sample_changed"), value("jit_sample_collisions"),
                value("jit_sample_repeat_ticks") / 24000.0, value("jit_sample_after_flush_ticks") / 24000.0,
                value("jit_sample_overhead_ticks") / 24000.0));
        } else text.append("代码指纹抽样不可用。\n");
        /* The count tells "many short waits" from "few long ones": the same total with ten
           times the operations means a different fix. */
        double tlbiMs = value("tlbi_wait_ticks") / 24000.0;
        long tlbiCount = value("tlbi_waits");
        double tlbiAvgUs = tlbiCount > 0 ? value("tlbi_wait_ticks") / 24.0 / tlbiCount : 0;
        text.append(String.format(Locale.ROOT,
            "访存轻量补表：尝试 %d，成功 %d；完整访存 helper %d 次\n"
            + "TLBI 等待 %.1f ms（%d 次，平均 %.1f μs）；翻译认领/发布等待 %.1f / %.1f ms\n"
            + "磁盘操作 %d 次，累计 I/O %.1f ms，最长 %.1f ms，当前等待 %d\n",
            value("tlb_refill_attempts"), value("tlb_refill_successes"), value("helper_mem"),
            tlbiMs, tlbiCount, tlbiAvgUs, value("jit_claim_wait_ticks") / 24000.0,
            value("jit_publish_wait_ticks") / 24000.0, value("disk_ops"), value("disk_ticks") / 24000.0,
            value("disk_max_ticks") / 24000.0, value("disk_pending")));
        /* Request size decides where the I/O cost lives: 4 KB requests mean many round trips
           to the phone's storage, 64 KB and up mean the storage itself is the floor. */
        long diskOps = value("disk_ops");
        long diskRead = value("disk_read_bytes"), diskWritten = value("disk_write_bytes");
        double avgKb = diskOps > 0 ? (diskRead + diskWritten) / 1024.0 / diskOps : 0;
        double diskMb = (diskRead + diskWritten) / 1048576.0;
        text.append(String.format(Locale.ROOT,
            "磁盘吞吐 读 %.1f MB / 写 %.1f MB，平均请求 %.1f KB，平均延迟 %.2f ms\n",
            diskRead / 1048576.0, diskWritten / 1048576.0, avgKb,
            diskOps > 0 ? value("disk_ticks") / 24000.0 / diskOps : 0));
        /* The per-exit fixed charge: system calls, aborts and traps all come through the
           helper. If this is large the guest is paying for many small exits, which no other
           line in this report shows. */
        long sysCalls = value("helper_syscall_calls"), allCalls = value("helper_all_calls");
        double sysMs = value("helper_syscall_ticks") / 24000.0;
        double allMs = value("helper_all_ticks") / 24000.0;
        text.append(String.format(Locale.ROOT,
            "退出/系统调用 %d 次，累计 %.1f ms（平均 %.2f μs）；全部 helper %d 次 / %.1f ms（平均 %.2f μs）\n",
            sysCalls, sysMs, sysCalls > 0 ? sysMs * 1000.0 / sysCalls : 0,
            allCalls, allMs, allCalls > 0 ? allMs * 1000.0 / allCalls : 0));
        StringBuilder hot = new StringBuilder();
        for (int k = 0; k < 3; k++) {
            long hkey = value("sysreg_hot_" + k + "_key");
            long hr = value("sysreg_hot_" + k + "_reads"), hw = value("sysreg_hot_" + k + "_writes");
            if (hr + hw == 0) continue;
            if (hot.length() > 0) hot.append("；");
            hot.append(String.format(Locale.ROOT, "S%d_%d_C%d_C%d_%d 读 %d 写 %d",
                hkey >> 14, (hkey >> 11) & 7, (hkey >> 7) & 15, (hkey >> 3) & 15, hkey & 7, hr, hw));
        }
        if (hot.length() > 0) text.append("热门系统寄存器 ").append(hot).append('\n');
        if (values.containsKey("resume_resolved")) {
            text.append(String.format(Locale.ROOT, "直接恢复 JIT %d 次，其中重新解析缓存 %d 次\n",
                value("fast_resumes"), value("resume_resolved")));
            text.append(String.format(Locale.ROOT,
                "恢复退出原因：状态/调试 %d，待处理请求 %d，中断 %d，定时器 %d，目标未缓存 %d，目标地址 %d\n",
                value("resume_fail_state"), value("resume_fail_request"), value("resume_fail_interrupt"),
                value("resume_fail_timer"), value("resume_fail_lookup"), value("resume_fail_target")));
        }
        if (values.containsKey("thermal")) text.append(String.format(Locale.ROOT,
            "宿主可用内存 %.0f MiB，温控等级 %d（0 表示无热压力）\n",
            value("host_available_bytes") / 1048576.0, value("thermal")));
        appendMemoryProfile(text);
        if (guestSummary != null) text.append(String.format(Locale.ROOT,
            "\nWindows 进程上报（距最近原生采样 %.1f 秒）\n", Math.max(0, elapsed - guestAt) / 1000.0)).append(guestSummary);
        return text.append("抽样复现不等于可直接复用；索引覆盖会漏记。以上不能直接证明存储缓存会提速。\n").toString();
    }

    private static String gpuCommand(long command) {
        String name;
        switch ((int)command) {
            case 0x0100: name = "查询显示"; break;
            case 0x0103: name = "设置显示输出"; break;
            case 0x0104: name = "刷新显示资源"; break;
            case 0x0108: name = "枚举 capset"; break;
            case 0x0109: name = "读取 capset"; break;
            case 0x010c: name = "创建 blob"; break;
            case 0x010d: name = "绑定 blob 输出"; break;
            case 0x0200: name = "创建 GPU 上下文"; break;
            case 0x0207: name = "提交 3D"; break;
            case 0x0208: name = "映射 blob"; break;
            default: name = "VirtIO 命令"; break;
        }
        return String.format(Locale.ROOT, "%s (0x%04X)", name, command);
    }

    private void appendGpu(StringBuilder text) {
        if (!values.containsKey("gpu_device")) return;
        text.append("\nGPU 调试\n配置协议 ").append(value("gpu_requested_capset") == 4 ? "DroidVM / Venus" : "UTM / Neptune");
        if (value("gpu_device") == 0) {
            text.append("，未发现 VirtIO GPU 设备\n\n");
            return;
        }
        long status = value("gpu_init"), capset = value("gpu_active_capset");
        String[] states = {"未启用 3D", "渲染器就绪", "协议不支持", "渲染库加载失败", "渲染库缺少接口",
            "渲染器初始化失败", "capset 能力检查失败", "能力缓冲区分配失败", "显存窗口建立失败"};
        text.append("，").append(status >= 0 && status < states.length ? states[(int)status] : "初始化状态未知");
        text.append(String.format(Locale.ROOT, "\n实际 capset %s，PCI SUBSYS_%04X1AF4\n",
            capset == 0 ? "未公布" : capset + " / 版本 " + value("gpu_capset_version") +
                " / " + value("gpu_capset_size") + " 字节", value("gpu_subsystem")));
        if (values.containsKey("gpu_worker"))
            text.append(String.format(Locale.ROOT,
                "GPU 专用线程%s，已处理 %d 条命令，轮询 %d 次，复位 %d 次，丢弃过期回包 %d 次\n",
                value("gpu_worker") == 0 ? "未启用" :
                    value("gpu_worker_busy") == 0 ? "等待任务" : "处理中",
                value("gpu_worker_commands"), value("gpu_worker_polls"),
                value("gpu_worker_resets"), value("gpu_worker_stale")));
        if (value("gpu_requested_capset") == 4 && values.containsKey("gpu_virgl2_size")) {
            long contexts = value("gpu_context_capsets");
            text.append("VirGL2（capset 2）").append(value("gpu_virgl2_size") == 0 ? "未启用" : "已公布");
            text.append("，上下文 ").append((contexts & (1L << 2)) == 0 ? "尚未创建成功" : "已创建");
            text.append("；Venus 上下文 ").append((contexts & (1L << 4)) == 0 ? "尚未创建成功" : "已创建").append('\n');
        }
        long stages = value("gpu_stages");
        String[] steps = {"读取 capset", "上下文", "创建 blob", "映射 blob", "提交 3D", "绑定 blob 输出",
            "绑定显示输出", "3D 像素回读"};
        text.append("本次运行曾成功回包");
        if (stages == 0) text.append("：暂无");
        for (int i = 0; i < steps.length; i++)
            if ((stages & (1L << i)) != 0) text.append(" · ").append(steps[i]);
        text.append('\n');
        long active = value("gpu_active_command"), failure = value("gpu_error_response");
        if (active != 0) text.append("采样时正在处理 ").append(gpuCommand(active)).append('\n');
        if (failure != 0) text.append(String.format(Locale.ROOT, "最近失败 %s，响应 0x%04X\n",
            gpuCommand(value("gpu_error_command")), failure));
        if (value("gpu_rejected_capset") >= 0)
            text.append("最近被拒绝的上下文 capset ").append(value("gpu_rejected_capset")).append('\n');
        if (values.containsKey("gpu_readback_frames")) {
            text.append(String.format(Locale.ROOT, "3D 像素回读成功 %d 次，失败 %d 次，最近资源 %d，返回值 %d\n",
                value("gpu_readback_frames"), value("gpu_readback_errors"),
                value("gpu_readback_resource"), value("gpu_readback_error")));
        }
        if (value("gpu_fence_sample") == 1) text.append(String.format(Locale.ROOT,
            "Fence 已登记 %d，成功回包 %d，失败回包 %d，队列%s\n", value("gpu_fences"),
            value("gpu_fences_delivered"), value("gpu_fences_failed"),
            value("gpu_fences_pending") == 0 ? "为空" : "有待回包"));
        else text.append("Fence 状态暂未采到\n");
        if (value("gpu_scanout_sample") == 1) {
            String output = value("gpu_output_active") == 0 ? "无有效画面" : value("virtio") == 0 ? "RAMFB" : "VirtIO";
            text.append(String.format(Locale.ROOT, "当前输出 %s%s，显示更新 %d 次\n",
                output, value("scanout_wait_flush") == 0 ? "" : "（等待刷新）",
                value("scanout_updates")));
        } else text.append("显示输出状态暂未采到\n");
        text.append("Android 已呈现 ").append(value("frames")).append(" 帧\n\n");
        if (values.containsKey("display_copy_wait_ticks")) {
            text.append(String.format(Locale.ROOT,
                "显示锁等待/持有累计 %.1f / %.1f ms，最长持有 %.3f ms\n"
                + "GPU 拷贝提交与完成累计 %.1f ms，其中 fence 等待 %.1f ms，最长 %.3f ms\n"
                + "缓冲槽忙 %d 次，生产者/拷贝槽忙 %d 次\n"
                + "静止等待 %d 次，新帧唤醒 %d 次，超时 %d 次\n\n",
                value("display_lock_wait_ticks") / 24000.0, value("display_lock_hold_ticks") / 24000.0,
                value("display_lock_hold_max_ticks") / 24000.0, value("display_copy_ticks") / 24000.0,
                value("display_copy_wait_ticks") / 24000.0, value("display_copy_wait_max_ticks") / 24000.0,
                value("display_slot_busy"), value("display_producer_busy"),
                value("display_waits"), value("display_event_wakes"), value("display_wait_timeouts")));
        }
    }

    private void appendMemoryProfile(StringBuilder text) {
        if (!values.containsKey("mem_samples")) return;
        long count = value("mem_samples");
        text.append(String.format(Locale.ROOT,
            "\n访存 C 路径：约 1/%d 抽样，%d 个样本；平均 %.3f μs，最长 %.3f ms\n",
            value("mem_sample_stride"), count, count == 0 ? 0 : value("mem_sample_ticks") / (24.0 * count),
            value("mem_sample_max_ticks") / 24000.0));
        appendBuckets(text, "回退来源", "mem_origin_", new String[]{"unknown", "guard", "writeback", "vector", "casp", "exclusive", "group", "forced", "refill"},
            new String[]{"未分类", "保护检查", "基址写回", "向量", "CASP寄存器限制", "独占访问", "分组重放", "强制慢路径", "补表失败"});
        appendBuckets(text, "指令类别", "mem_kind_", new String[]{"single", "pair", "literal", "ldra", "ordered", "exclusive", "cas", "casp", "atomic", "vec_multi", "vec_single", "unknown"},
            new String[]{"单次读写", "成对读写", "常量加载", "认证加载", "有序读写", "独占", "CAS", "CASP", "原子", "多结构向量", "单结构向量", "未分类"});
        appendBuckets(text, "实际路径（可重叠）", "mem_path_", new String[]{"ram", "mmio", "abort", "code", "cross", "align", "rom"},
            new String[]{"RAM", "MMIO/非RAM", "异常", "代码页写入", "跨页", "未对齐", "ROM"});
        text.append("补表失败：");
        String[] reasons = {"cross", "align", "tail", "retry", "fault", "tag"};
        String[] labels = {"跨页", "未对齐", "页尾", "重复补表", "页表/权限", "无法建立快速映射"};
        for (int i = 0; i < reasons.length; i++) text.append(labels[i]).append('=').append(value("refill_failed_" + reasons[i])).append(' ');
        text.append('\n');
        for (int rank = 0; rank < Math.min(8, value("mem_hot_count")); rank++) {
            String prefix = "mem_hot_" + rank + "_";
            text.append(String.format(Locale.ROOT,
                "热点%d EL%d PC=%016x 指令=%08x TTBR=%016x，样本%d，C耗时%.3f ms\n",
                rank + 1, value(prefix + "level"), value(prefix + "pc"), value(prefix + "insn"),
                value(prefix + "context"), value(prefix + "count"), value(prefix + "ticks") / 24000.0));
        }
        text.append("C耗时不含汇编保存/恢复寄存器，包含宿主调度等待；热点替换会漏记。\n");
    }

    private void appendBuckets(StringBuilder text, String title, String prefix, String[] keys, String[] labels) {
        text.append(title).append("：\n");
        for (int i = 0; i < keys.length; i++) {
            long count = value(prefix + keys[i] + "_count");
            if (count != 0) text.append(String.format(Locale.ROOT, "  %s：%d 样本，%.3f ms\n",
                labels[i], count, value(prefix + keys[i] + "_ticks") / 24000.0));
        }
    }

    synchronized void flush() throws IOException {
        if (writer != null) writer.flush();
        Files.write(new File(directory, "summary.txt").toPath(), summary().getBytes(StandardCharsets.UTF_8));
    }

    private synchronized byte[] snapshot() throws IOException {
        ByteArrayOutputStream output = new ByteArrayOutputStream();
        if (!closed) flush();
        output.write(summary().getBytes(StandardCharsets.UTF_8));
        for (String name : new String[]{"performance-previous.txt", "performance.txt"}) {
            File file = new File(directory, name);
            if (file.isFile() && file.length() <= limit) {
                output.write(("\n--- " + name + " ---\n").getBytes(StandardCharsets.UTF_8));
                Files.copy(file.toPath(), output);
            }
        }
        return output.toByteArray();
    }

    void export(OutputStream output) throws IOException { output.write(snapshot()); }

    @Override public synchronized void close() throws IOException {
        if (closed) return;
        closed = true;
        try { flush(); } finally { writer.close(); writer = null; }
    }
}
