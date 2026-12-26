package org.windowsios.android;

import java.util.Locale;

/** Evidence-based hints, never a claim that a kernel is patched or a failure diagnosed. */
final class GunyahCompatibility {
    static boolean isSm8650(String soc) {
        if (soc == null) return false;
        return soc.trim().toUpperCase(Locale.ROOT).matches("SM8650(?:[-_ ].*)?");
    }

    static String advice(String soc, String stage, int errno) {
        String common = "Gunyah 失败阶段：" + stage + "，errno=" + errno + "。";
        if (errno == 1 || errno == 13)
            return common + "检查 Root、SELinux 与 VM 创建进程的地址空间归属；这不等于 SM8650 内存缺陷。";
        if (errno == 2 || errno == 19)
            return common + "检查内核是否提供 /dev/gunyah 和所需驱动。";
        if (errno == 25)
            return common + "当前 ioctl 与设备内核 ABI 不匹配，停止而非尝试猜测其它 ioctl。";
        if (isSm8650(soc) && ("memory".equals(stage) || "start".equals(stage))) {
            if (errno == 12)
                return common + "SM8650 有公开的大数组内核分配失败报告；也可能是普通内存不足、锁页限制或碎片。"
                    + "检查 vm_mgr_mm.c 的 kvcalloc/kvfree 修复及内核日志。";
            return common + "SM8650 还存在 Qualcomm SCM VMID 共享/回收处理的修复线索。"
                + "需对照内核日志与对应源码，应用侧不会盲目重试或修改 SCM 权限。";
        }
        return common + "保留原始错误与内核版本后定位；不自动降级到 JIT。";
    }

    static String deviceNotice(String soc) {
        if (!isSm8650(soc)) return "Root 成功仅表示辅助程序可访问内核，仍需验证内存注册、启动与中断能力。";
        return "检测到 SM8650：公开实现报告部分 8 Gen 3 内核存在 Gunyah 大数组分配和 SCM VMID 问题。"
            + "当前检查未验证此设备是否存在这些问题，空 VM 创建成功不代表 Windows 启动可用。"
            + "优先验证用户态内存布局与 RM 兼容方案；不刷写内核、不安装内核模块、不反复重试启动。";
    }
}
