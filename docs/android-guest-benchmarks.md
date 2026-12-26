# Windows ARM64 客体基准测试

这套工具用于区分计算吞吐、访存延迟、多线程扩展、系统等待和文件 I/O 的开销。
计算负载由静态链接的原生 ARM64 C 程序执行，PowerShell 和 Python 只负责启动与汇总。
测试不修改驱动、启动项、电源计划或服务；文件测试只使用自己创建并在关闭时删除的临时文件。
“设置”测试会正常关闭已有设置窗口再打开，其他应用保持原状。

## 测试内容

| 项目 | 含义 | 单位 |
| --- | --- | --- |
| integer_dependency | 有数据依赖的整数运算链 | 百万循环每秒 |
| integer_independent | 四条相互独立的整数运算链 | 百万循环每秒 |
| float64 | 四条双精度乘加链 | MFLOP/s |
| simd_float32 | 四组 128 位向量乘加 | MFLOP/s |
| cache_read_256k | 重复读取 256 KiB 连续数组 | MiB/s |
| memory_read_32m | 顺序读取 32 MiB 数组 | MiB/s |
| memory_copy_32m | 复制 32 MiB 数据，结束后逐字节核对 | MiB/s |
| pointer_chase_4m | 4 MiB 区域内随机、依赖前一次结果的指针访问 | ns/access |
| page_chase_32m | 32 MiB 区域内每 4 KiB 页一个节点的随机访问 | ns/access |
| qpc_read | 查询高精度时间的调用开销 | ns/call |
| atomic_single | 单线程原子递增 | 百万操作每秒 |
| cpu_threads_1/2/4 | 相同整数内核在 1、2、4 个线程上的总吞吐 | 百万循环每秒 |
| event_pingpong | 两个线程通过事件往返唤醒 | ms/roundtrip |
| sleep_1ms/10ms | 请求休眠 1/10 ms 的实际平均耗时 | ms/call |
| process_spawn | 创建并等待同一原生程序的空子进程退出 | ms/process |
| file_cached_read_8m | 重复读取已经预热的 8 MiB 文件 | MiB/s |
| file_direct_read_8m | 通过 NO_BUFFERING 读取相同大小的文件 | MiB/s |
| file_write_flush_4k | 每次写 4 KiB 后调用 FlushFileBuffers | ms/write+flush |
| settings_launch | 原生 ShellExecuteEx 激活到窗口连续响应消息 | ms/window_response |

前 21 项默认运行，“设置”单独选择。吞吐越高越好；延迟越低越好。
256 KiB 只是工作集大小，不承诺完全命中某一级硬件缓存。
页间随机访问包含数据缓存与地址翻译成本，不能直接解释为纯 TLB 延迟。
NO_BUFFERING 绕过 Windows 文件缓存，Android 后端及存储仍可能有缓存。
带刷新的写测试测量接口可见的完成时间，不据此声称具备断电持久性。

每项先预热并选择工作量，默认采三轮，报告中位数和范围。
休眠和进程创建使用固定次数；其他项目的校准目标是每轮约 150 ms，工作量有上限。
线程吞吐包含线程创建、启动和回收，短测量时需要结合这些固定开销解释。
休眠测试不调整 Windows 计时器分辨率；Sleep(1) 超过 1 ms 本身不代表模拟器故障。
结果包含工作量、校验值、客体 QPC 耗时、粗粒度 GetTickCount64 和进程 CPU 时间。
两种客体时钟都可能受模拟器影响；电脑端任务往返耗时包含排队和传输，不能替代内核运行时间。
本工具没有把这些数值换算成 CPU-Z 分数。

## 编译

在电脑的仓库目录执行：

```powershell
.\scripts\build_guest_benchmark.ps1
```

产物为 `build/android/guest-bench/winanvm-bench-arm64.exe`，同目录包含客体运行脚本。
`-Architecture x64` 仅用于电脑上验证工具逻辑，不作为手机性能对照。

## 通过现有 agent 自动测试

电脑直连手机调试桥即可，不依赖 ADB。使用调试台当前显示的手机地址和令牌：

```powershell
python .\scripts\run_guest_benchmarks.py --url http://PHONE_IP:8769 --token-file .cache/android/guest-debug-lan-token.txt --quick
```

完整三轮测试并附带“设置”启动计时：

```powershell
python .\scripts\run_guest_benchmarks.py --url http://PHONE_IP:8769 --token-file .cache/android/guest-debug-lan-token.txt --settings
```

只测计算和线程：

```powershell
python .\scripts\run_guest_benchmarks.py --url http://PHONE_IP:8769 --token-file .cache/android/guest-debug-lan-token.txt --cases integer_dependency float64 cpu_threads_1 cpu_threads_2 cpu_threads_4
```

脚本核验 ARM64 PE、上传程序、比对 SHA-256 并执行自检，然后逐项投递。
“设置”在当前登录用户会话执行，其余项目由服务执行。
每项完成即保存原始结果、`summary.csv` 和 `report.md`；中断后按终端显示的路径恢复：

```powershell
python .\scripts\run_guest_benchmarks.py --url http://PHONE_IP:8769 --token-file .cache/android/guest-debug-lan-token.txt --resume build/android/guest-bench/run-TIMESTAMP
```

恢复时使用同一份二进制；已经完成的项目不会再运行。
如果提交任务后响应丢失，脚本会停下并提示检查 App 队列，不自动重复投递。
agent 执行长任务时暂不更新心跳，旧心跳本身不能证明服务已经退出。

## 客体内直接运行

把 `winanvm-bench-arm64.exe` 和 `run_guest_benchmarks.ps1` 放在同一目录，在客体终端执行：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\run_guest_benchmarks.ps1 -Quick
```

完整三轮并计时打开“设置”：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\run_guest_benchmarks.ps1 -Settings
```

不需要管理员权限；选择可写的工作目录即可。原生程序也可单项运行：

```bat
winanvm-bench-arm64.exe --case page_chase_32m --rounds 3 --target-ms 150
```

## 怎么解释结果

先固定 vCPU、RAM、JIT 容量、Windows 版本、温度和供电，停止同时运行 CPU-Z 等重负载。
冷启动与暂停恢复分开测，保存原始数据再比较引擎版本。

- 整数、浮点都慢：优先检查热执行、寄存器和 helper 开销。
- 连续读取较快、依赖访问很慢：继续检查缓存、软件 TLB、页表遍历和权限检查。
- 单线程尚可、2/4 线程总吞吐增长很少：继续检查调度、竞争和跨核同步。
- 计算尚可、事件和进程创建很慢：继续检查系统调用、线程唤醒和 Windows 服务激活。
- 缓存读较快、直接读或每次刷新很慢：继续检查虚拟磁盘请求到完成通知的链路。

这些是下一步调查方向，不是自动根因判定。确认“反复翻译”还需要对齐引擎的翻译耗时、
缓存清空、dispatcher/helper、TLBI 等宿主采样。
