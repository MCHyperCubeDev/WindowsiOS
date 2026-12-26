# Android 引擎优化总验收审查

审查日期：2026-11-28。范围仍是 Android ARM64 引擎的七类开销。
本次依据当前源码、r15 核验记录、实际 APK 字节和新读取的设备连接状态。
总目标尚未完成：现有用例证明特定路径的行为和成本变化，
没有证明真实手机上 Windows 的整体速度、功耗和温度已经改善。

## 当前可交付版本

- APK：`build/android/windows-arm64-engine-paths-20261128-r15.apk`
- SHA256：`b3b517db442bc784a7c659defb787eafa1569efb4efc1b92b6de213a5e954e7d`
- 分阶段说明：[android-engine-paths-20261128.md](android-engine-paths-20261128.md)
- 核验：`build/android/engine-paths-20261128/fill-compaction/verification-r15.json`
- 汇总审查：`build/android/engine-paths-20261128/acceptance/audit.json`

## 按原目标逐项审查

| 原目标 | 当前实现与直接证据 | 尚未证明或仍有的成本 |
| --- | --- | --- |
| 软件 MMU | 主 RAM 直接定位、冷页轻量回填、映射窗口最近命中；MMU、几何和映射窗口检查通过，NDK 回填链 scalar 且无普通 libc/TLS | 正常 JIT 访存仍有软件 tag 检查；通用 Fastmem 尚未接入。真实 Windows 的走表频率、覆盖率和 CPU 时间缺当前数据 |
| 权限检查 | 分组范围与对齐检查、读写/PAN/EL 表、撤销权限后缓存代码回退；完整状态差分与故障矩阵通过 | 权限判断本身不能删除；单次访问和不适合分组的访问仍保留检查。净节约未在真机测量 |
| 保留寄存器搬运 | 128 条整数驻留区间；SVC/ERET 九个被调用方保留 GPR 驻留；原生映射和汇编探针对照通过 | 访存、helper、块边界及寄存器压力仍会结束驻留；未实现所有寄存器跨所有边界常驻 |
| 跨页访问 | 普通 scalar/pair/SIMD 和至多 64 字节结构访问有两页检查；不连续页面使用每核暂存；权限失败、部分写与失效差分通过 | 原子/对齐受限访问及特殊内存仍可能走完整 helper；实际跨页占比与冷区容量代价缺真机数据 |
| 异常 | SVC/ERET 可跳过全量 SIMD 保存及九个 GPR 槽搬运；真实汇编往返和完整回退状态检查通过 | 其他异常仍完整保存；轻量命中率、预检拒绝成本及真实系统中的收益未知 |
| TLB 失效 | 重复请求合并、有效填充去重、饱和清单压缩、stash 批量写保护屏障；MMU、stash、清单压缩和远端 ack 专项通过 | 真实大工作集仍可能扫描；压缩、额外遍历和屏障策略本身有成本，未证明真实进程切换净收益 |
| 多核同步 | 请求序号/确认保留，长等待使用有界 futex，独立暂存区和并发发布专项通过 | ARM64 用户态仿真不穷尽 Android 内核/硬件弱内存交错；手机持续多核交互、调度与温度尚未验收 |

三种证据分别记录，不能互相替代：

1. ARM64 用户态执行测试：检查架构状态、故障、请求确认和指定路径。
2. Android NDK 编译、反汇编、APK 核验：检查实际打包字节及调用约束；未在手机执行。
3. 真实 Android Windows 负载：当前缺失，仍是完成总目标的必需证据。

## 本次设备门槛检查

08:10～08:13（UTC+08:00）实际检查：

- ADB 5037 和 5038 均无已连接设备。
- mDNS 发现无线调试服务，但按实际发现的地址和服务名连接均被拒绝，不能视为设备已连接。
- 实际执行 `python scripts/vm_display_debug.py --perf 30 ...`，
  返回 `adb.exe: no devices/emulators found`，没有产生运行样本。
- 目前没有可读取的手机 VM PID、当前已安装 APK、Windows 负载或温度。

原始设备列表、mDNS 和采集失败输出保存在
`build/android/engine-paths-20261128/acceptance/`。
此前的 `vm-performance (5).txt` 早于这些优化，不能充当当前 r15 的性能结果。

## 恢复设备连接后的验收

先确认手机安装包的实际引擎字节/版本、VM 进程存活和客体当前状态，
再用相同 Windows 镜像、vCPU/内存/JIT 配置、负载与温度起点做前后对照。
使用现有诊断工具采集冷启动和稳定运行窗口，避免把开机、暂停/恢复、
空闲和交互负载混为一组。

```powershell
python scripts/vm_display_debug.py --perf 30
```

如果手机当前运行的是之前安装的安兔兔包名版本，使用：

```powershell
python scripts/vm_display_debug.py --perf 30 --package com.antutu.ABenchMark
```

脚本原先把 `run-as` 和广播目标包固定成 `org.windowsios.android`，
不能采集修改包名的安装版本。现已分别处理安装包名和代码中的原广播动作；
普通版本仍为默认。历史安兔兔 APK 的实际哈希与安装记录一致，
DEX 内确有原动作 `org.windowsios.android.CAPTURE_VM_DISPLAY`。
本地模拟 ADB 测试覆盖两个包名的完整采集命令链和实时事件读取。
`capture-target.json` 会记录本次指定包、ADB 端口和设备参数，避免混淆结果。
这不表示手机当前仍装有该历史版本；连接后必须重新验证实际安装包与引擎。

现有工具现在同时输出逐样本 `performance.csv` 和
`performance-summary.json`。无需重新编译 APK 即可使用；当前 r15 包已经
提供新增原始字段。派生指标包括：

| 指标 | 含义与分母 |
| --- | --- |
| `tlb_refill_success_pct` | 成功轻量回填 / 轻量回填尝试，不是全部客体访存的快路径比例 |
| `tlb_cross_refill_success_pct`、`tlb_cross_walks_per_attempt` | 两页回填成功率，以及每次尝试的实际走表数 |
| `tlb_window_hint_hit_pct` | PA 窗口缓存命中 /（命中 + 注册表扫描），不含先命中的普通 RAM |
| `memory_full_helpers_per_s` | 完整访存 helper 调用频率 |
| `exception_eret_light_pct` | 轻量恢复 /（异常 helper + ERET helper），异常计数含其他 trap，不能标为仅 SVC 命中率 |
| `exception_eret_full_helpers_per_s` | 异常 helper + ERET helper 减去轻量恢复后的频率 |
| `tlbi_sleep_attempts_per_s` | 同步休眠尝试频率，不等于成功入睡或节约的 CPU 时间 |
| `tlb_*_fill_compactions_per_s`、`tlb_*_fill_records_removed_per_s` | 用户/内核清单压缩及移除记录频率 |
| `helper_wall_ms_per_s`、`mean_helper_wall_us` | C helper 累计墙钟耗时及平均值，包含等待，不含完整汇编保存/恢复 |
| `mean_tlbi_wait_us`、`mean_tlb_user_switch_us` | 同步等待和进程 TLB 切换的平均墙钟耗时 |

字段缺失、计数下降/中途归零或非原子采样造成比例不一致时，省略对应派生指标，
不补零、不夹成 100%。采集中出现多个不同 `session_ms` 会拒绝整组汇总。
采集工具 15 项本地测试通过，含重置、缺失、比例分母、单位、CSV/JSON、
双包名路由、原有输出图片与视频测试。旧记录分析只能验证解析流程，不能作为 r15 真机结果。

重点检查每核 CPU 时间、完整访存 helper、轻量回填/异常命中、
TLBI 等待与休眠、进程切换耗时、窗口查询/清单压缩计数、
JIT 体积与刷新，以及呈现、实际响应和持续温度。
单独 FPS、构建成功、模拟环境微基准或减少的指令数均不足以验收。

如果某项新增快路径的容量、扫描或唤醒成本抵消收益，应按当前真机证据修订，
而不是继续累积未经验证的优化。此处没有批准减少权限、异常或同步保证。

08:17～08:20 再次检查时仍无已连接设备，无线调试地址继续拒绝连接；
安兔兔包名的实际采集也在运行前因无设备退出。此前多轮都遇到相同设备门槛。
当前可独立完成的行为验证、打包核验和采集链路修复已交付；
下一步依赖授权 Android ADB 连接恢复，尚不能进行性能验收或宣布总目标完成。
