# SM8650 Gunyah 内核修复参考

来源是 DroidVM FAQ 的公开问题线索，并经补丁原文核对。这里保存原作者补丁，未对手机内核应用、未刷写内核、未安装模块；不将其描述为应用内已经修好的问题。

## 1. 大内存元数据分配

来源：https://github.com/Andy312432/android_kernel_samsung_sm8650_gunyah/commit/3d8767092fa186b77dfcbc5fd14b53ae17b04bb2

文件 `0001-large-memory-kvcalloc.patch` 将 `drivers/virt/gunyah/vm_mgr_mm.c` 的 pinned-page 指针数组和 memparcel entry 数组从 kcalloc 改为 kvcalloc，并对所有相应释放路径改为 kvfree。原实现要求连续的内核分配，来宾规模大时容易失败；kvcalloc 允许 vmalloc 回退。

4 KiB 页、64 位指针下，4 GiB 来宾单是 pages[] 就约 8 MiB。这个问题与来宾 backing hugepage 池耗尽不是同一问题，预留大页不替代该修复。

原文件 Git blob 前缀 `f7ddfd82910ac` 与 Android common `android14-6.1-2025-05_r7` 的该文件吻合。其它厂商内核仍需比较源码，不能只凭 SM8650 型号认定适用。

## 2. Qualcomm SCM VMID

来源：https://github.com/Andy312432/android_kernel_samsung_sm8650_gunyah/commit/b2ffff284b1f8b6cd79c280fb746b27fb6f0cbae

文件 `0002-qcom-scm-vmid.patch` 修改 `drivers/virt/gunyah/gunyah_qcom.c`：共享前向资源管理器查询 self VMID 并转换为 SCM 可识别的 VMID，统一 ACL bitmap 的转换。回收目标继续是 HLOS。该补丁还含有回收阶段查询但未使用的 self_vmid，移植时应审查，不能仅看提交标题。

原文件 Git blob 前缀 `be5363f53bd88` 同样与指定 Android common 标签吻合。Root 权限、应用侧调小 RAM、重复 VM_START 均不等于修正内核 SCM 所有权处理。

## 使用边界

- 应在设备实际内核源码副本上先检查差异和 `git apply --check`，结合配置、工具链与设备启动要求单独构建验证。
- 本仓库没有设备完整内核树，因此未执行补丁应用或内核构建，不保证任何型号已验证有效。
- 应用中的 SM8650 检查仅给出诊断线索；ENOMEM、ENODEV 或 VM_START 失败本身不能确诊这两个问题。
- 不自动设置 SELinux permissive、不修改 /dev/gunyah 权限、不安装大页模块、不循环重启失败 VM。

相关资料：

- https://droid-vm.github.io/en/guide/faq
- https://droid-vm.github.io/en/guide/hugepage
- https://raw.githubusercontent.com/Droid-VM/crosvm/droidvm/hypervisor/src/gunyah/aarch64.rs

后者另记录 OPPO SM8650 6.1 对 SET_BOOT_CONTEXT 返回 ENODEV，以及旧 RM 拒绝 lowmem reserved-memory fence 的情况；这些是该实现特定的阶段/配置兼容逻辑，不把所有 ENODEV 当成可忽略。当前 host 基础层固定 6.1 ABI、不调用 SET_BOOT_CONTEXT，也未接入这些 DTB 策略。
