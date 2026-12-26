# crosvm / Gunyah 模式与 SM8650 兼容性

独立 Gunyah 实验模式的 VMM 已从 QEMU 替换为 **crosvm**；Gunyah 仍是硬件虚拟化接口。原 JIT 模式保持原入口。未打包 APK，未修改或刷写手机内核，未安装内核补丁/模块；尚未取得实体 SM8650 上 Windows 启动与操作证据。

## 当前执行链路

1. 首页进入 crosvm / Gunyah 独立页面。
2. 导入 `gunyah-crosvm-runtime-userspace.zip`。内置清单要求 `backend=crosvm, layout=2`，只接受19个指定用户态文件，每个 SHA-256 都须匹配。新目录是 `runtime-crosvm-v2`，不复用旧 QEMU 目录和 ZIP。
3. 导入独立 raw `windows-gunyah.img` 副本，不使用原 JIT 系统盘。需要匹配 Gunyah EDK2、保护 DMA 池和 ARM64 Windows VirtIO 驱动。
4. 每次在私有0700运行目录生成 `disk.qcow2`，仅该差分层可写，基础raw盘作只读backing。退出不合并写入；监督器确认退出并回收子进程后，清理该session的差分层和临时目录。退出未确认时保持文件和启动锁，避免删除仍在使用的磁盘。
5. Root 监督器只接受 `crosvm run --hypervisor gunyah`，验证 AArch64 ELF，阻止其它hypervisor/QEMU参数或软件回退。保持stdin租约、父死亡、TERM/KILL、wait/reap、初始化超时及内核模块syscall禁用。
6. 固定初测配置：1 vCPU、1024 MiB、64 MiB swiotlb、`--protected-vm-without-firmware`、`--simplefb width=1280,height=720,poll-hz=30`，末尾payload为 `edk2-gunyah.fd`。不启用3D、动态GPU blob、内核模块准备或自动分parcel。
7. crosvm `--vnc-server` 仅监听127.0.0.1随机端口，使用每次启动随机的8字符密码。RFB 3.3/3.7/3.8客户端支持VNC type2认证，配置密码时拒绝NoAuth降级；请求RAW/CopyRect/DesktopSize，最多30次/秒。Unix私有控制socket仍位于0700运行目录。
8. 控制使用crosvm的Unix **SEQPACKET**：发送JSON字符串 `"Powerbtn"` 等，每个消息一个packet，期待 `"Ok"`。已移除QMP握手、qmp.sock和QEMU启动配置。
9. 切后台或停止时关闭租约并清理VMM；旧实例未确认退出前禁止再次启动。键鼠通过单线程队列发送，只允许丢弃积压的MOVE，DOWN/UP不合并。

crosvm命令行参考DroidVM的历史源码 `af002f57b08b7d993c32cf4d5157111341e8d7b5`。固定运行时的静态字符串也含 `vnc-server`、`simplefb`、screen绑定和`Powerbtn`，但静态字符串不证明执行成功；预构建清单未提供完全可复现的二进制到源码commit映射。

## 运行时与文件

- `GunyahCrosvmConfig.java`：严格typed argv，固定Gunyah，限制内存/CPU、socket长度、路径keyvalue字符与回环认证；不提供自由参数串。
- `CrosvmControlProtocol.java`：有限控制命令与packet校验。
- `GunyahActivity.java`：独立UI、导入、Root启动、VNC与生命周期。
- `GunyahDiskOverlay.java`：最小QCOW2 v3差分层，显式raw backing扩展、refcount/L1元数据；不重写基础盘。
- `GunyahRuntimeInstaller.java`：外部ZIP内容必须与App内置清单逐项一致；拒绝旧QEMU包、模块、Root管理器、路径穿越、重复及超限条目；fresh staging原子发布。
- `scripts/prepare_gunyah_runtime.py`：固定预构建提交 `c4998e150a08f0e60d141591fd63ea0010eb4f75` 和Git blob，生成新crosvm ZIP及manifest，不执行下载的ARM64程序。
- 原生 `host/gunyah.*`、`host/gunyah_memory.*` 和最小6.1 runner仍供独立接口实验，不替代crosvm的Windows执行链路。

运行时包含 `usr/bin/crosvm`、`usr/share/droidvm/edk2-gunyah.fd`、17个直接 `.so`。crosvm SHA-256为 `cd3693ba876720f7ab7c08e5d6358101336f3bbcdb3d7d4f324ac29274bf6a7b`，固件为 `21b9749d87541200d805473cc3257eb98801e9882228e9d64ecdeaf16ecef227`。不包含QEMU可执行文件/固件/data、vars、模块和Root管理器二进制。哈希证明文件身份，不证明原厂内核兼容。该预构建还依赖设备系统库，实际loader/API兼容需设备验证。

旧 `gunyah-runtime-userspace.zip` 如果仍在build目录中，仅是此前QEMU实验产物，新导入器不会接受它。

## SM8650 无内核补丁边界

公开报告中的大内存pages[]/parcel高阶内核分配和Qualcomm SCM VMID问题，不会因换VMM自动消失：

- 小内存、单primary payload+DTB LEND RWX和少量固定SHARE RW可以作为保守起测，不能保证Windows桌面可用。
- memfd对齐、prefault、mlock和MADV_COLLAPSE仅准备backing，不修复pages[]的kcalloc或SCM所有权。
- SM8650旧eager-parcel RM可能因许多小parcel返回NORESOURCE，不默认套用较新SM8750的chunked策略。
- LEND与SHARE均经过SCM平台钩子，切换操作不是通用绕过。
- `/dev/gunyah_share`、kvcalloc、hugepage-reserve等额外模块不属于本目标，监督器禁止加载模块。
- 旧RM的lowmem reserved-memory fence、SET_BOOT_CONTEXT差异须匹配设备内核；不一概忽略ENODEV。

Gunyah VM内存注册绑定创建进程的mm；crosvm在同一Root进程创建、注册并运行，App不接收Root创建后的VMfd来注册App内存。

保护模式的宿主不能任意读取LEND RAM，因此需要匹配的共享DMA池和Windows驱动。Windows自带NVMe驱动不等于Gunyah提供NVMe控制器；本模式当前选择VirtIO Block，原生NVMe保护DMA路线仍未验证。

## 验证与限制

- crosvm参数、Root监督器、VNC认证、控制packet、runtime导入和QCOW2差分层都有独立宿主测试。
- 原生NDK构建与App Java编译只验证代码接入，不证明手机启动。
- 没有调用真实su、没有安装APK或模块、没有修改设备内核/SELinux。
- 实体SM8650的GH_VM_START、固件画面、Windows驱动加载、桌面、输入和磁盘读写仍待验证。

设备基础信息采集：

```powershell
pwsh -File scripts/collect_gunyah_device.ps1 -Port 5038
```

脚本只读取Root身份、内核/SoC/设备节点/内存与已加载模块，不启动VM或修改配置。

## 参考

- https://github.com/Droid-VM/crosvm/blob/af002f57b08b7d993c32cf4d5157111341e8d7b5/src/crosvm/cmdline.rs
- https://raw.githubusercontent.com/Droid-VM/DroidVM/master/app/src/main/java/cn/classfun/droidvm/daemon/vm/backend/CrosvmBackendInstance.java
- https://raw.githubusercontent.com/Droid-VM/DroidVM-Prebuilts/c4998e150a08f0e60d141591fd63ea0010eb4f75/prebuilt-arm64-v8a.json
- https://droid-vm.github.io/en/guide/faq
- https://raw.githubusercontent.com/Droid-VM/crosvm/droidvm/hypervisor/src/gunyah/aarch64.rs
- https://raw.githubusercontent.com/Droid-VM/crosvm/droidvm/hypervisor/src/gunyah/mod.rs
