# JIT Root CPU 亲和度

JIT模式新增可选宿主CPU核集合设置，默认保持现有自动选核。此设置不是来宾vCPU数量，也不是逐个vCPU绑定不同核心；选择的CPU集合应用于所有运行中的JIT vCPU线程，由宿主调度器在该集合内调度。

## 使用

首页“JIT CPU”选择在线宿主CPU。列表显示CPU编号、可读时的capacity及最大频率，不根据编号猜大核/小核。保存自定义集合后，下次启动JIT会请求Root。选择少于虚拟CPU数量的宿主核会使多个vCPU共享，未必更快。恢复自动后下次启动不调用su。

虚拟机性能页追加亲和度状态，逐vCPU列出TID和/proc status的Cpus_allowed_list。内核可能按cpuset或在线CPU裁剪所选集合，Root不保证越过这些约束。helper读回实际mask；裁剪、Root拒绝、离线核或设置失败明确报告，不循环重试权限拒绝。

## 实现

- `MainActivity`保存`jitCpuAffinity`并通过Intent交给VM进程；原JIT启动签名、vCPU数量与crosvm模式不变。
- `android_vm.c`仅在进入`hv_run`时发布TID/run epoch，将线程命名为`win-vcpu-N`，退出时撤销发布。暂停恢复会更换epoch或重建线程。
- `JitCpuAffinitySession`在worker观察新发布，只对vCPU TID调用Root辅助程序；/proc读取process/thread starttime，helper再次核对，恢复后对新线程重新应用。默认自动策略不启动此Root控制worker。
- `cpu_affinity_helper.c`为独立Root PIE，校验UID、进程/线程启动时间、Tgid、严格vCPU线程名称、CPU在线集合及stdin租约，然后逐线程set/get affinity并输出实际结果。只使用sched_setaffinity，不修改全局cpuset/cgroup、频率、热保护或其它进程。
- `RootCpuAffinity`使用固定参数和shell引用，严格解析THREAD/DONE/ERROR协议，输出有界，支持超时/取消、single-flight与冷却。

设定可能部分成功后遇到线程退出，错误输出保留已执行结果；不宣称事务回滚。用户应检查实际mask。Linux对TID的设置系统调用与/proc身份检查不能合成原子操作；实现前后都检查身份与名称以缩小线程退出/编号复用窗口。

## 验证边界

CPU列表与/proc解析、Root协议与超时取消测试、真实Linux子线程set/get affinity回归、Android NDK原生构建及App Java编译用于验证实现。尚无手机端Root权限、SELinux、cpuset和暂停恢复现场的实测收益。未打包APK。
