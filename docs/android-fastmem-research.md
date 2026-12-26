# Android 无 Root 访存优化研究

日期：2026-11-23。范围：Android ARM64 宿主、Windows ARM64 完整客体、软件 JIT，无 KVM。

## 结论

普通应用权限足够创建共享内存别名、保护映射、撤销和重建映射。
独立探针已验证这些基础操作，但尚未把 mmap/故障回退式 Fastmem 接入引擎，也没有手机性能数据。
当前 APK 已接入范围更小的栈读取窗口，仍使用软件 TLB 校验，详见末尾的接入记录。
值得继续研究的是**有限地址窗口、每个 vCPU 独立视图、失败回退现有软件 TLB**。
是否启用取决于有效映射覆盖率、失效频率和实际收益。

完整 Windows 的地址空间、权限和多核失效处理，与 Dolphin 的客体不同。
不能以“普通 RAM 能直接映射”推导出“Windows 所有访存都可以直接执行”。

## 本轮核对的上游实现

完整源码副本和下载地址保存在 `build/android/fastmem-research/`，原始 URL 见
`sources.json`；这些是研究材料，不参与 App 构建。

- Dolphin PR #13768：`Core: Create fastmem mappings for page address translation`，
  GitHub API 返回合并时间 `2026-02-04T21:20:36Z`，合并提交
  `c4b913d9da37558daebfa9a1abf5b52539f3ea22`。
  PR 明确说明：页表访问可以变快，更新页表的场景可能变慢；通过 `tlbie` 触发映射更新；
  它还说明有效 TLB 容量发生变化的准确性取舍。此取舍不能直接套到 Windows。
- Dolphin `MemArenaAndroid.cpp`：共享内存 backing、预留 `PROT_NONE` 区域、
  `MAP_SHARED | MAP_FIXED` 映射及 `mprotect`。
  文件映射始终落在自己已预留的区域内。
- Dolphin `HW/Memmap.cpp`：`TryAddLargePageTableMapping` /
  `CanCreateHostMappingForGuestPages` 检查较大宿主页中各客体页是否连续。
  可读和可写映射分别收集；不齐备时不会直接开放整张宿主页的写权限。
- Dolphin `JitArm64_BackPatch.cpp`：故障处理先匹配 JIT 的具体访问代码范围，
  再把对应访问改为慢路径并重试。并非把任意 App 崩溃当作客体缺页。
- Dynarmic `interface/A64/config.h`：分别提供软件页指针表和 Fastmem；
  Fastmem 失败可以重新编译并回退。其默认地址镜像选项不能用于我们未经检查的
  Windows 高位地址，否则不同地址可能错误地落到同一个槽。
- Android 官方页大小说明：宿主页大小需要运行时查询，不能把 4096 写死。

本轮读取了这些文件的实际代码；没有声称复现上游游戏基准。

## 当前引擎已经具备什么

| 位置 | 当前行为 | 对 Fastmem 的意义 |
| --- | --- | --- |
| `android/native/android_memory.c::hv_android_ram_open` | memfd + 共享映射，随后关闭 fd | backing 已合适；动态别名映射需要保留 fd 并管理生命周期 |
| `core/cpu.h::HvTlbEntry` | 每项 32 字节，读/写/执行 tag 分开，软件页为 4 KiB | 保留权限和跨页检查的现有回退 |
| `core/translate.c::translate_mem_impl` | 普通访问内联查询 TLB；失败走 refill/helper | 新路径应复用慢路径，不另写一套 MMU |
| `core/translate.c::plan_adjacent_groups` | 最多八条紧邻访问共用一次范围检查 | 当前已减少部分逐次查表成本，Fastmem 的收益要与此默认配置比较 |
| `core/mmu.c::hv_tlb_switch_user` | 按地址空间保存和恢复用户 TLB 条目 | 单个全局 Fastmem 视图不能替代它 |
| `core/mmu.c::hv_tlbi_drop_remote_va`、`core/machine.c` 请求队列 | 处理跨 vCPU 失效与确认 | 新视图也必须纳入失效协议 |
| `core/mmu.c::tlb_fill` / `write_guard` | 代码页、只读页、监视页不允许普通快速写入 | 新别名不能绕过这些限制 |
| `host/enter.S` | 执行 JIT 时 SP 保存客体栈值，调用 C 时切回宿主栈 | 信号回退必须为每个 vCPU 配置备用信号栈并恢复精确状态 |

检查 Android 运行路径未发现现成的 SIGSEGV/SIGBUS Fastmem 回退。
`host/winvm.c` 中的 Darwin 信号日志实现不属于 Android 接入方案。

## 四个实际障碍

### 地址空间大小

当前 MMU 支持最高 48 位客体 VA。完整 48 位区域本身为 256 TiB。
若使用每 4 KiB 一项、每项 8 字节的平坦软件指针表，仅一张表就需要 512 GiB。
预留巨大虚拟区域不等于分配等量物理内存，但是否能预留仍受宿主 VA 布局限制；
不能假定 Android 可以为每个 vCPU 和每种权限准备完整窗口。

小窗口需要验证高位地址和范围。截断高位、直接取模会产生别名错误。
稀疏多级表避免巨大平坦表，却增加相关指针加载，也未必比现有 TLB 更快。

### 多核和进程切换

`mmap`/`mprotect` 作用于整个 App 进程，而不是单个 vCPU 线程。
两个 vCPU 可以同时运行不同 Windows 进程，同一个客体 VA 可以对应不同物理页。
至少需要不同虚拟视图，或保证只共享已证明等价的映射。

各视图仍会竞争宿主进程的映射管理开销；每次客体切换都批量 `mmap`
可能把每次访存的成本转成切换卡顿。

### 4 KiB 客体页和 16 KiB 宿主页

宿主不能靠一次 `mprotect` 为同一 16 KiB 页里的四个 4 KiB 子页设置不同权限。
四个客体页若物理上不连续，也不能用一张普通文件映射表达。

可试验的保守策略是：同一宿主页范围全部有效、物理连续且对齐、权限兼容，
才建立直接视图；否则使用软件 TLB。
只读映射可以更宽松，但读写覆盖率必须分别统计。本轮模型有意采用更严格的
权限一致策略，代码页和监视页全部拒绝，尚不是最终映射准入规则。

### 精确异常、代码写入和 DMA

信号中不能直接调用现有复杂 helper、加锁、打印或任意访问共享引擎状态。
应仅识别属于自己的故障，转入预生成回退入口；普通宿主故障交回原处理器。
需要记录每个访问点的客体 PC、寄存器映射和写回状态，并保留原子访问语义。

客体 CPU 写代码页、设备 DMA 改代码页、TLBI、PAN、TTBR/TCR/SCTLR 更新，
都必须同时处理视图与现有缓存。保护一个视图不会保护同一 backing 的所有别名。
暂停恢复也不能保存宿主别名指针，而应重新建立派生映射。

## 本轮最小实验

新增 `tests/test_fastmem_probe.c`，不连接 Windows 磁盘、不链接进 App。

通过项：

1. 同一 memfd 的零拷贝别名可读写，原始 RAM 能看到更新。
2. 两个视图的同一槽位可以指向不同 backing 页。
3. 一个别名只读时，写入产生可识别故障，原始 backing 仍可写。
4. 空洞和撤销后的映射禁止访问；重映射后读取新页。
5. 修改一个视图不会替换另一个视图。
6. 关闭 fd 不破坏已存在映射；动态重映射仍需持有 backing fd。
7. 4K/16K 纯逻辑模型拒绝混合权限、非连续物理页、MMIO、代码和监视页。

验证环境：

- WSL x86_64，普通用户 uid 1000，实际宿主页 4096 字节：全部通过。
- NDK r30，`aarch64-linux-android28` 静态构建，`-Wall -Wextra -Werror`：
  编译通过；在仓库 QEMU AArch64 用户态运行器中全部通过。
- QEMU 运行器同样报告 4096 字节页。**没有验证真实 Android 内核、16 KiB 内核、
  SELinux 下的行为、多核失效竞争或 Windows 启动。**

探针输出映射替换和权限修改的平均耗时，原始记录在
`build/android/fastmem-research/probe-host.log` 和 `probe-arm64.log`。
这些数值只描述该环境的系统调用实验，不能转换成手机 JIT 提速比例。

WSL 重跑：

```sh
cd /mnt/g/GitHub/WindowsiOS
cc -std=c11 -O2 -Wall -Wextra -Werror -UNDEBUG tests/test_fastmem_probe.c \
  -o build/android/fastmem-research/fastmem-probe-host
build/android/fastmem-research/fastmem-probe-host
```

## 推荐的下一步

先在设备上确认：TLB 慢路径原因、地址空间切换与 TLBI 频率、代码页写保护频率，
以及候选窗口的实际覆盖率。引擎已有 `slow_why`、`tlb_miss_kind`、`refills`、
`stash_*`、`sync_ticks` 等计数，应优先复用；这些计数不能单独说明热路径总成本。

若覆盖率和更新频率合适，再做默认关闭的有限窗口原型：

1. 持有 RAM backing fd，并处理创建失败、正常停止、重启和暂停恢复。
2. 每个 vCPU 使用独立有界视图，并验证地址高位、EL/PAN 和地址空间标识。
3. 第一阶段仅接普通标量读；写入、跨页、原子、MMIO 和未满足粒度的页走原路径。
4. 接完整的失效和代码页保护流程；任何未支持状态都退回现有实现。
5. 用相同 Windows 负载比较默认引擎和原型：交互延迟、吞吐、映射更新耗时、
   故障率、内存开销、长时间正确性。没有优势就不启用。

以上为独立探针阶段的结果；后续引擎接入如下。

## 首次 APK 接入：栈读取窗口

2026-11-23 接入 Android JIT，默认开启，回退开关为 `HV_STACK_WINDOW=0`。
这是软件 micro-TLB 的尝试，不是前文的 mmap/SIGSEGV Fastmem；没有引入信号处理器、
宿主地址空间别名或新依赖，也不要求 Root/KVM。

初版对全部普通标量读使用单页窗口，交替访问两个页的基准出现明显退化，未采用。
交付版只覆盖以 SP 为基址、立即数偏移、无写回的普通标量读；普通堆访问、写入、
原子、SIMD、成组访问和冷路径保留原实现。栈窗口未命中时查询原 TLB，再按需要
走 refill/helper；跨页、MMIO、不可读页和精确异常都由既有流程处理。

每个 vCPU 的 EL0、EL1、EL1+PAN 各保留一个指向实际 TLB 条目的指针，使用
`HvCpu` 原有的 24 字节填充空间，不增加结构体尺寸。命中时仍检查完整地址标签和
读取权限，不复制独立的映射或权限。TLBI、地址空间切换、权限撤销及槽位复用会
作用于同一条目；全量清空和暂停恢复重新绑定指针，宿主指针不写入暂停文件。
App 内部调试报告的 `jit` 行包含 `stack_read_window=1`，表示路径已启用，
不是窗口命中率或性能测量。

验证记录：

- NDK r30 原生库、测试程序和完整 APK 编译成功。
- ARM64 测试在 QEMU 用户态执行，访存对照通过：冷热路径布局、两种 TLB 布局、
  标量宽度和符号扩展、页边界、MMIO、精确 fault、EL/PAN/LDTR 权限，以及
  full/page/user/kernel/range/ASID/remote 失效后重新映射和解除映射。
  这里的 remote 测试调用远端失效入口，不等于真实多核并发压力测试。
- 四个 vCPU 的窗口指针在新进程恢复时重新初始化，恢复后执行栈读取成功。
- 完整核心测试仍有同环境基线的 5 项失败：4 项计时器频率检查和 1 项 USB
  临时目录测试；未新增失败。
- APK 的 v2 签名、16 KiB ZIP 对齐、固件/驱动资源校验通过；包内原生库与
  本次构建的打包产物逐字节一致。

生成代码的定量对照（八次读取与 ALU 指令交错的循环，EL1）：

| 工作负载 | 关闭：热/冷及常量字数 | 开启：热/冷及常量字数 |
| --- | --- | --- |
| 同页栈读取 | 93 / 162 | 77 / 210 |
| 栈/堆交替读取 | 93 / 162 | 85 / 186 |
| 两个堆页交替读取 | 92 / 162 | 92 / 162 |

热路径更短，但冷路径及总生成代码变大；增加的指针读取也有成本。
QEMU 环境的计时波动明显，不能证明实际手机加速，不能据此承诺交互延迟改善。
尚未验证真实 Android/16 KiB 内核、Windows 启动和多核压力下的性能、稳定性。

产物：`build/android/windows-arm64-stack-window.apk`（41,431,145 字节）。
SHA-256：`729d18c66762a2e210633341388fe1689381fa3d5d8bc947b4bce263804aadc4`。
日志及包内库清单：`build/android/jit-check/stack-window*`；完整构建日志：
`build/android/stack-window-apk-build.log`。

引擎源码指纹已改变：安装前应在旧版恢复已有暂停状态，并正常关闭 Windows。
旧版暂停文件不会被强制加载或删除，但不能在这份 APK 中继续恢复。
