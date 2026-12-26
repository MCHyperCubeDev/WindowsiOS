# Android ARM64 原生映射第一版

本版在现有 ARM64 JIT 中增加两条默认路径，目标是减少执行时的状态搬运与地址检查。它仍是完整系统的软件模拟，不要求 root 或 KVM。

## 已接入

- **整数寄存器驻留**：在最多 32 条连续整数指令内，让原来需要频繁从 HvCpu 读写的客体 x6、x7、x15 驻留宿主寄存器；x18、x28 映射到该片段未使用的寄存器。输入只加载一次，修改结果在片段结束时提交。只有预计减少搬运时才采用。
- **复用访存映射**：同一基址、同一有效范围的最多 8 次访存，可以跨越安全的整数指令，共用一次范围/TLB 检查。基址修改、暂存寄存器冲突、特殊指令等会结束复用；检查失败后按客体顺序重放，保留 MMIO、只读页、代码页和缺页异常处理。
- **SIMD 状态修复**：轻量 TLB refill 不保存活跃的 SIMD 寄存器，因此将诊断所需的 getenv/calloc 移到进入 JIT 前的初始化阶段，避免首次 refill 调用 libc 损坏 SIMD 状态。
- **采样**：perfSample 增加 jit_mapped_runs、jit_mapped_insns、jit_mapped_memory_insns。vm_display_debug.py 将其导出为 jit_compiled_mapped_*_per_s。这是新编译代码的覆盖量，不能当作实际执行次数或 CPU 利用率。

分支、内存访问、系统指令和 SIMD 等边界之前提交整数映射状态；断点边界也会截断片段。没有实现跨 TB 的寄存器驻留，也没有把 Windows 全部虚拟地址直接映射到 Android 地址空间。页权限、TLBI、异常和设备语义仍由引擎维护。

## 开关与入口

Android 默认 HV_NATIVE_MAP=1。引擎现有 knob 接口接受 HV_NATIVE_MAP=0/1，并触发翻译缓存刷新，便于同负载对照。HV_GROUPS=-1 仍可关闭访存分组；HV_GROUPS=1 使用原有分组规划器。逐指令 trace 和 HV_K3 会关闭整数片段映射。

主要实现：core/translate.c、core/machine.c、core/mmu.c；采样出口在 android/native/android_vm.c。

## 验证记录

构建使用仓库缓存的 Android NDK r30。静态 ARM64 测试通过 WSL 的 qemu-aarch64 用户态执行，日志在 build/android/native-mapping/：

| 检查 | 结果 |
| --- | --- |
| 整数映射差分，含两种代码布局、链式执行开关、flags/SP/SIMD/异常状态 | 3232 项通过 |
| 分组访存与读窗口，含 MMIO/ROM/跨页/代码页/权限失效 | 通过 |
| MMU | 5206 项通过 |
| SMP 冷翻译发布、远程 TLB 失效与暂停 | 通过 |
| NVMe 异步顺序、错误、复位、关闭及完成通知 | 通过 |
| Python 显示调试导出 | 9 项通过 |

专项样例：连续整数循环热代码 99 → 39 条宿主指令，分隔访存循环 90 → 29 条。WSL 单轮时间分别为 17.339 → 6.985 ms 和 14.971 → 10.037 ms。它们证明这些样例的热路径缩短，**不能代表手机上的 Windows、CPU-Z 或打开应用会获得相同比例的提速**。

全套 Android core 测试保留了旧环境基线中的 5 项失败：4 项计数器检查和 1 项 USB 测试临时文件路径检查，没有新增失败。test_memory_runs 的旧 --bench 模式另有热代码大小断言失败，使用改动前 translate.c 也能复现；本版专项使用 --mapped-bench，不把旧断言记为通过。

## 安装后的验收

使用正常关机后的冷启动，不恢复旧引擎保存的暂停状态。待系统后台负载稳定，分别测 CPU-Z、进程创建、线程交接、同步刷盘和设置启动；同时记录编译耗时与映射覆盖，区分冷启动和热运行。当前尚无本版真机性能结果，不能承诺整体 10 倍提升。

## Android 原生编译加强

后续检查发现：虽然引擎已经使用 Android 自建的 memfd RX/RW JIT 别名，不依赖 iOS 的调试器授权，但 C 引擎只配置了 Cortex-X4 调优，没有启用宿主已经要求具备的 LSE。二者不是同一件事：mtune 改变指令调度偏好，march 决定可以生成哪些指令。

winvm_core 和 windowsandroid 现改用 `-march=armv8-a+lse -mno-outline-atomics`。启动检查原本就要求 HWCAP_ATOMICS，因此不增加 CPU 特性门槛；直接生成宿主 LDADD/CAS/SWP 等指令，避免每次原子操作调用通用运行时分发函数。保留既有内存顺序，未通过放松 acquire/release 或删除同步来换速度。

两份 libwindowsandroid.so 的反汇编中，对 `__aarch64_*` 原子辅助函数的直接 BL 调用点从 **119 处降到 0 处**。这是静态调用位置，不是运行频次或提速百分比。原始反汇编、统计和测试保存在 `build/android/android-native/`。

同时修正映射覆盖统计：hv_translate_place 实际在翻译锁外并行执行，三个计数器改用 relaxed 原子更新，采样侧用原子读取，避免漏记与数据竞争。四线程新增检查同时编译 1024 个映射块，核对 1024 个片段、8192 条指令的精确增量。统计反映成功放入 JIT 空间的代码，不代表执行量；重复编译但未发布的代码也可能计入。

加强版在 WSL ARM64 用户态环境通过上述 3232 项差分、5206 项 MMU、访存、SMP 和 NVMe 检查；全套核心测试仍为同一组 5 项基线失败。Android 真机表现仍待安装后测量。x18 继续保留，Android 也将其用于 ShadowCallStack；完整 Fastmem 仍需独立处理页权限、进程视图及跨核失效。

参考：[LLVM 原子分发实现](https://reviews.llvm.org/D91157)、[Android CPU 特性检查](https://developer.android.com/ndk/guides/cpu-features)、[Android ShadowCallStack](https://source.android.com/docs/security/test/shadow-call-stack)。
