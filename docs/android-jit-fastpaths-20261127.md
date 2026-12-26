# Android JIT 快路径扩展（2026-11-27）

本轮处理三类路径：受寄存器限制的 CASP、可直接读写虚拟 CPU 字段的系统寄存器，以及异常/系统调用返回时的分支缓存解析。没有修改客体驱动、虚拟 CPU 频率、TLBI 策略或 GPU 呈现路径。

## 1. CASP 寄存器重映射

原有快路径只接受不包含 JIT 保留寄存器的比较/替换寄存器对，且不接受包含 XZR 的 x30/x31 寄存器对。其他合法组合整条调用完整访存 helper。

现在这些组合先检查地址、对齐和软件 TLB，再借用普通寄存器对执行宿主 CASP。替换值先暂存，避免输入与借用寄存器重叠；比较结果写回后恢复借用的寄存器。保留原指令的宽度及 acquire/release 位。普通寄存器组合继续使用原有较短实现。

检查失败发生在借用寄存器之前，因此补表、MMIO、权限异常和代码页写入仍能看到原始客体寄存器。合法 RAM 的冷 TLB 可以先走轻量补表再重试，不需要完整 C 访存模拟。

## 2. 系统寄存器内联及统计

新增 ACTLR_EL1、AFSR0_EL1、AFSR1_EL1、PAR_EL1、AMAIR_EL1 的读写内联，ESR_EL1/FAR_EL1 的写内联，以及 CNTKCTL_EL1 的写内联。CNTKCTL 写入同时更新供已翻译代码使用的 `el0_cnt` 权限位。

这些优化保持当前虚拟 CPU 的寄存器模型。EL0 对这些 EL1 寄存器的访问仍交由 helper 产生精确异常。MMU、GIC 和会改变定时器输出的写操作继续使用原有处理。

部分字段位于 HvCpu 的较大偏移处，字段写入现在会在 STR 立即数范围之外先计算地址。

原有系统寄存器热点计数只在 `stats_interval` 开启时更新，Android 默认采样拿不到可靠数据。本轮让 Android 的剩余 MRS/MSR/SYS helper 正常计数，使用独立的 64 位读写原子计数，避免多个 vCPU 的竞争和低 32 位进位污染写计数。启动新 VM 前清空统计。该榜单表示剩余 helper 调用频率，不是客体代码的 CPU 时间热点榜。

## 3. 保存状态后的直接恢复

原有 `hv_ijc_resolve()` 同时服务轻量汇编 thunk 和完整 helper。轻量 thunk 仍让客体 SIMD 寄存器保持在宿主寄存器中，因此在缓存跟踪表接近容量时必须拒绝可能调用 libc 清表的路径。

完整 helper 已保存客体 SIMD，不必沿用该限制。新增 `hv_ijc_resolve_saved()` 复用相同的目标查找和映射验证，允许在完整 helper 内执行已有的跟踪表重置。`fast_resume()` 使用该入口；轻量汇编 thunk 仍使用原入口。

本轮未增加第二套目标缓存，也没有放宽 CPU 退出请求、全局清空、停止世界、中断、定时器、目标对齐及执行状态检查。

每秒性能报告新增：

- `resume_resolved`：IJC 未直接命中，但在完整 helper 内成功找到已有代码。
- `resume_fail_state`：状态、调试模式或停止点要求退出。
- `resume_fail_request`：CPU 退出请求、全局清空或停止世界。
- `resume_fail_interrupt` / `resume_fail_timer`：中断或到期定时器。
- `resume_fail_lookup`：目标无法解析，包括尚未编译或映射无法验证。
- `resume_fail_target`：目标地址的对齐或 EL/地址区间不匹配。

这些是恢复尝试的累计计数，不应直接当作耗时百分比。App 摘要显示恢复成功次数和退出原因。

## 验证

新增 `tests/test_jit_fastpaths.c`，Android 目标为 `android_jit_fastpaths_test`。测试链接本次 `libwindowsandroid.so`；一个直接进入已翻译 ERET 的测试另链接同源 `host/enter.S`，以便在汇编入口保持隐藏导出的情况下，验证 guest SIMD 活跃时的完整 helper 清表。

真机 Redmi K70 Pro：

- 新增快路径检查：**6,888 项，0 失败**。
- MMU 回归：**5,794 项，0 失败**。
- 分组访存回归：**52 项，0 失败**。

覆盖全部合法 CASP 比较/替换寄存器对、两种宽度、四种内存顺序编码、比较成功/失败、保留寄存器及 SP 地址、拆分/平铺代码布局、未对齐、MMIO、只读映射、PAN、代码页写入和不存在的内存；系统寄存器覆盖所有 Rt（包括 XZR）及 EL0 精确异常。

另外测试两颗 vCPU 并发对同一个 128 位计数执行 CASP，每种布局合计成功增加 20,000 次，并检查借用寄存器恢复和完整访存 helper 计数；测试预热后 1,000 次真实 SVC/ERET 往返，以及缓存容量边界、SIMD 保存、必须退出的条件和 JIT 清空。

QEMU user-mode 的匹配前后对比使用相同测试、当前结构定义及 Android 编译路径，替换为修改前保存的 C 实现；它不代替手机实测。测试中的普通 RAM CASP 完整 helper 调用从 **1,080 降至 0**，EL1 系统寄存器 helper 调用从 **832 降至 0**。两版差分架构状态检查均无失败；旧版不满足新快路径及新诊断要求，完整测试报告相应的失败。

原始记录位于 `build/jit-fastpaths-20261127/`：

- `before.log` / `after.log`
- `device-fastpaths.log`
- `device-mmu.log` / `device-group-replay.log`
- `apk-build.log`
- `change.patch`

完整 Android APK 构建和相关 Java 断言测试通过，包括性能报告新增字段。构建脚本中的可选 QEMU 磁盘工具集成检查报告 SKIP；上面的 ARM64 JIT QEMU 测试是单独运行的。

## 交付与限制

APK：`build/android/windows-arm64-jit-fastpaths-20261127-antutu.apk`，包名 `com.antutu.ABenchMark`。与本次普通构建相比，仅修改 Manifest 的应用 ID、provider authority 和相关权限名；DEX、资源和原生库内容相同。签名与 16 KiB ZIP 对齐验证通过。

代码变化会改变休眠快照的引擎构建标识，更新前应在 Windows 内正常关机，更新后冷启动。不要依赖旧引擎保存的休眠状态继续运行。

这些检查证明覆盖路径减少了 helper/调度往返并保持预期行为，没有测量 Windows 整体 CPU、功耗、温度或帧率的前后收益。系统寄存器计数增加了剩余系统指令 helper 的原子计数开销，其整机影响也需要相同负载实测。
