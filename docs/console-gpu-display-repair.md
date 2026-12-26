# 控制台 VirtIO 显示修复尝试

这次针对 2026-11-26 现场的显示拓扑做修复尝试：`ROOT\BasicDisplay`
与 `VioGpu3D` 同时运行，RAMFB 内锁屏继续更新，但 Android 选择的
VirtIO 输出停在资源 288、generation 25、updates 22。该资源的内容
后来变成了远程会话的桌面。此证据不能单独证明所有问题都由拓扑造成。

修复选择控制台中唯一已连接的 `PCI VEN_1AF4 / DEV_1050` 显示目标，
临时应用后核对活动路径，再保存到 Windows 显示配置。它不把 RAMFB
替换成 GPU 成功的验收结果，也不修改 VirtIO flush 和帧同步规则。

## 原脚本的问题与改动

- 原脚本在调用者会话中运行，从 RDP 或服务 session 0 执行时不能操作
  本地控制台显示。新 ARM64 原生 helper 从 LocalSystem 调试服务启动
  专用的控制台进程，连接当前输入桌面，因此也可用于未登录的锁屏。
- 不再依赖 PowerShell Add-Type 编译，也不手工计算 CCD 结构偏移。
- `QDC_ALL_PATHS` 会返回同一目标的多个候选源；新实现按适配器 LUID
  和 target ID 合并，优先当前活动路径。遇到两个不同的已连接 VirtIO
  目标会停止，不擅自选择一个。
- 即使原配置只剩一个 VirtIO 目标，也会请求重新应用模式；不再因
  “已经是单显示器”提前返回，漏掉对停滞显示路径的重新配置。
- 修改前用独占新文件保存活动路径和 mode。只有检查到一个正确的
  VirtIO 活动目标后才保存新布局；应用、核对或持久化失败都会尝试恢复，
  并在日志中打印恢复返回码。备份仍保留供手动恢复。
- 安全模式拒绝 Apply / Restore，保留基本显示的恢复入口。

## 构建和执行

在开发电脑运行：

```powershell
.\scripts\build_guest_display.ps1
```

输出为 `build/android/guest-display/`。构建脚本会编译 x64 / ARM64，
并运行不调用真实 modeset 的事务测试。面向虚拟机的 ZIP 只包含
ARM64 helper、调用脚本、本文档和可直接交给调试 agent 的脚本。

已有 WindowsiOS LocalSystem 调试服务时，优先投递：

```powershell
python scripts/guest_debug_client.py --url http://PHONE_IP:8769 run --shell powershell --command-file build/android/guest-display/repair_gpu_display_agent.ps1 --timeout 300
```

令牌仍从原来的环境变量读取。投递脚本将 helper 写入客体
`%ProgramData%\WindowsiOS\DisplayRepair\<随机目录>`，核对 SHA256，
先查询控制台，再尝试应用并记录备份路径。它不会安装计划任务、
修改 GPU 驱动、禁用 BasicDisplay 或主动断开 RDP。

已把 helper 放进虚拟机时，也可从调试台的后台 CMD 执行：

```bat
C:\path\guest-display-arm64.exe --query C:\path\before.bin
C:\path\guest-display-arm64.exe --apply C:\path\before.bin
```

从本地已登录的管理员控制台执行调用脚本也可以。普通 RDP 进程不是
LocalSystem，工具会拒绝跨会话操作；请使用已有调试服务。

如果画面没有改善，在本次 Windows 启动期间恢复：

```bat
C:\path\guest-display-arm64.exe --restore C:\path\before.bin
```

CCD LUID 在重启后不保证稳定，因此备份检查会拒绝跨启动恢复。
时钟被大幅校正也会使启动时间校验拒绝恢复；不要绕过校验硬套旧 LUID。
修复不承诺能恢复已经损坏的客体图形驱动。

## 验证

代码测试覆盖候选路径合并、断开的备用输出、多 GPU 歧义、原结构不被
改写、备份身份与越界拒绝，以及验证失败不修改、应用失败、选错输出、
持久化失败的恢复。还在开发电脑只读查询了真实显示路径，确认没有
VirtIO 设备时返回 1168，未调用真实 SetDisplayConfig。

截至本次修改，ADB 已离线，尚未在客体运行 Apply，不能宣称 GPU
锁屏、Android Surface 或 RDP 切换已经修好。恢复连接后的验收必须
同时观察：VirtIO `SET_SCANOUT[_BLOB] / RESOURCE_FLUSH`、
Android Surface 的可见帧，以及锁屏和桌面内容；工具退出码 0 仅代表
显示拓扑 API 通过。
