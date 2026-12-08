package org.windowsios.android;

import java.io.ByteArrayOutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Comparator;

public final class VmPerformanceLogTest {
    public static void main(String[] args) throws Exception {
        Path directory = Files.createTempDirectory("vm-performance-");
        try {
            VmPerformanceLog log = new VmPerformanceLog(directory.toFile(), 512);
            log.append("elapsed_ms=0 ready=0 sampler_us=100");
            assert log.summary().contains("等待虚拟机初始化");
            log.append("elapsed_ms=1000 ready=1 jit_translations=123 jit_bytes=1048576 jit_capacity_bytes=536870912"
                + " jit_sampling=1 jit_sample_stride=64 jit_sampled=10 jit_sample_repeats=3 jit_sample_after_flush=2 sampler_us=200");
            assert log.summary().contains("已编译 123 个块") && log.summary().contains("30.0%");
            for (int i = 2; i < 50; i++) log.append("elapsed_ms=" + i * 1000 + " ready=0 sampler_us=100");
            assert log.summary().contains("已编译 123 个块");
            ByteArrayOutputStream report = new ByteArrayOutputStream();
            log.export(report);
            assert report.toString("UTF-8").contains("elapsed_ms=49000");
            for (String name : new String[]{"performance.txt", "performance-previous.txt"})
                assert Files.size(directory.resolve(name)) <= 512;
            log.close();
            assert Files.readString(directory.resolve("summary.txt")).contains("已结束");
            report.reset();
            log.export(report);
            log.close();
            try (VmPerformanceLog next = new VmPerformanceLog(directory.toFile(), 512)) {
                assert next.summary().contains("等待虚拟机初始化");
            }
            try (VmPerformanceLog detailed = new VmPerformanceLog(directory.toFile(), 8192)) {
                detailed.append("elapsed_ms=1000 ready=1 sampler_us=200 phase=2 mem_sample_stride=2048"
                    + " mem_samples=2 mem_sample_ticks=48000 mem_sample_max_ticks=24000"
                    + " mem_origin_group_count=2 mem_origin_group_ticks=48000"
                    + " mem_path_ram_count=2 mem_path_ram_ticks=48000 refill_failed_cross=3"
                    + " mem_hot_count=1 mem_hot_0_pc=-4096 mem_hot_0_context=-8192"
                    + " mem_hot_0_insn=4181721120 mem_hot_0_level=1 mem_hot_0_count=2 mem_hot_0_ticks=48000");
                detailed.guest(123, 1000, 2, "{\"name\":\"ready=1 elapsed_ms=999999\"}", "CPUZ PID=42 CPU=90.0%/单核\n");
                String summary = detailed.summary();
                assert summary.contains("1 次采样，有效 1 次") && summary.contains("观测 1.0 秒");
                assert summary.contains("分组重放：2 样本，2.000 ms") && summary.contains("跨页=3");
                assert summary.contains("PC=fffffffffffff000") && summary.contains("TTBR=ffffffffffffe000");
                assert summary.contains("CPUZ PID=42");
                detailed.append("elapsed_ms=2000 ready=1 fast_resumes=99 resume_resolved=4"
                    + " resume_fail_state=1 resume_fail_request=2 resume_fail_interrupt=3"
                    + " resume_fail_timer=4 resume_fail_lookup=5 resume_fail_target=6");
                assert detailed.summary().contains("直接恢复 JIT 99 次，其中重新解析缓存 4 次");
                assert detailed.summary().contains("状态/调试 1，待处理请求 2，中断 3，定时器 4，目标未缓存 5，目标地址 6");
                report.reset(); detailed.export(report);
                assert report.toString("UTF-8").contains("guest_session_ms=123 guest_elapsed_ms=1000 phase=2 guest_json=");
            }
            try (VmPerformanceLog gpu = new VmPerformanceLog(directory.toFile(), 8192)) {
                gpu.append("elapsed_ms=1000 ready=1 gpu_device=1 gpu_requested_capset=4 gpu_init=6"
                    + " gpu_active_capset=0 gpu_subsystem=16 gpu_rejected_capset=-1");
                assert gpu.summary().contains("capset 能力检查失败");
                assert gpu.summary().contains("实际 capset 未公布，PCI SUBSYS_00101AF4");
                gpu.append("elapsed_ms=2000 ready=1 gpu_device=1 gpu_requested_capset=4 gpu_init=1"
                    + " gpu_active_capset=4 gpu_capset_size=160 gpu_subsystem=4352 gpu_stages=11"
                    + " gpu_active_command=520 gpu_error_command=512 gpu_error_response=4613 gpu_rejected_capset=1"
                    + " gpu_fence_sample=1 gpu_fences_pending=1 gpu_fences_delivered=2"
                    + " gpu_worker=1 gpu_worker_busy=1 gpu_worker_commands=124 gpu_worker_polls=18"
                    + " gpu_worker_resets=2 gpu_worker_stale=3"
                    + " gpu_scanout_sample=1 gpu_output_active=1 virtio=0 frames=37");
                String gpuSummary = gpu.summary();
                assert gpuSummary.contains("实际 capset 4 / 版本 0 / 160 字节，PCI SUBSYS_11001AF4");
                assert gpuSummary.contains("采样时正在处理 映射 blob (0x0208)");
                assert gpuSummary.contains("响应 0x1205") && gpuSummary.contains("上下文 capset 1");
                assert gpuSummary.contains("队列有待回包") && gpuSummary.contains("当前输出 RAMFB");
                assert gpuSummary.contains("GPU 专用线程处理中，已处理 124 条命令");
                assert gpuSummary.contains("复位 2 次，丢弃过期回包 3 次");
                gpu.append("elapsed_ms=2200 ready=1 display_lock_wait_ticks=24000 display_lock_hold_ticks=48000"
                    + " display_lock_hold_max_ticks=12000 display_copy_ticks=72000 display_copy_wait_ticks=24000"
                    + " display_copy_wait_max_ticks=12000 display_slot_busy=2 display_producer_busy=3"
                    + " display_waits=5 display_event_wakes=4 display_wait_timeouts=1");
                assert gpu.summary().contains("显示锁等待/持有累计 1.0 / 2.0 ms");
                assert gpu.summary().contains("最长持有 0.500 ms");
                assert gpu.summary().contains("fence 等待 1.0 ms");
                assert gpu.summary().contains("静止等待 5 次，新帧唤醒 4 次，超时 1 次");
                gpu.append("elapsed_ms=2500 ready=1 gpu_device=1 gpu_stages=192"
                    + " gpu_readback_frames=3 gpu_readback_errors=1 gpu_readback_resource=256 gpu_readback_error=5");
                assert gpu.summary().contains("绑定显示输出 · 3D 像素回读");
                assert gpu.summary().contains("3D 像素回读成功 3 次，失败 1 次，最近资源 256，返回值 5");
                gpu.append("elapsed_ms=3000 ready=1 gpu_device=1 gpu_fence_sample=0 gpu_scanout_sample=0");
                assert gpu.summary().contains("Fence 状态暂未采到") && !gpu.summary().contains("当前输出 RAMFB");
                report.reset();
                gpu.export(report);
                assert report.toString("UTF-8").contains("gpu_error_response=4613");
            }
            System.out.println("PASS: automatic summary, bounded export, memory buckets, high PCs and independent guest telemetry");
        } finally {
            try (java.util.stream.Stream<Path> paths = Files.walk(directory)) {
                paths.sorted(Comparator.reverseOrder()).forEach(path -> {
                    try { Files.delete(path); } catch (java.io.IOException error) { throw new RuntimeException(error); }
                });
            }
        }
    }
}
