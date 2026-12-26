# Android 窗口融合实施进度

日期：2026-11-28。完整目标未完成，规范仍为 `android-seamless-mode-plan.md`。

| 范围 | 源码/验证状态 | 实际设备状态 |
| --- | --- | --- |
| 统一 WinanVMAgent 服务 | 同一 EXE 的用户会话 worker、受控管道、Job 生命周期、独立融合连接、短期一次性凭据已接通 | 已自更新至 1.5.2，在线版本与客体 EXE SHA256 均核验 |
| WGC 能力验证 | 区分 API 支持与实际画面验证；专用窗口连续变化取帧 | USB 更新后的实际 VM 再次取得 23 帧，13 红/10 绿、focus=true、hardware=true；证据 `build/android/fusion-p0/usb-fusion-probe.json` |
| 任意应用画面/窗口命令 | 未实现稳定窗口 ID、持续帧流、尺寸和焦点操作；`ready=false` | 未验收 |
| Android 悬浮窗 | manifest、授权入口和权限状态查询已补上；CLI 授权后核验实际状态 | APK 已安装；ADB 授权后应用内 `Settings.canDrawOverlays` 返回 true。窗口展示本身仍未实现 |
| 全屏 Activity/最近任务 | 尚未完成 | 未验收 |
| 宿主 CLI | 直接 ADB 启动、状态、暂停/继续、保存、客体命令与程序启动、文件传输、输入、显示诊断和融合诊断 | start/status/pause/resume/exec/launch/put/capture 曾在实际 VM 验证，无需 UI 自动化 |
| 更新 | 构建配套 agent/APK；agent 自更新清理与替换串行化；CLI 可等待指定在线版本 | 配套 APK 与 1.5.2 已部署；旧 1.5.1 正常自更新至 1.5.2 并重新上线，未用手工替换恢复 |
| 完整 3D 保存 | D3D11 资源和受限绘制状态重建有进展；整机快照的 ring、共享映射与同步恢复未完成 | 普通 Windows 活动 3D 会话仍不能持久保存 |

3D 的最新验证、具体边界、测试命令和待做项见 `android-3d-checkpoint.md`。本机真实 GPU 的跨进程 Draw 验证不能代替 Android 整机验证。

当前实际包名为 `com.antutu.ABenchMark`，Java namespace 为 `org.windowsios.android`。同一手机另有默认包时不得误部署；CLI 操作带 `--package com.antutu.ABenchMark`。USB 设备序列号为 `385885c`，被端口 5038 的 ADB 服务持有；默认 5037 服务设备列表为空不代表 USB 未连接。本轮所有真机操作指定 `--port 5038 --serial 385885c`。

最新安装包为 `build/android/fusion-p0/windows-arm64-fusion-p0-com.antutu.ABenchMark.apk`，SHA256 `8B188E58901B1E5F3E51B1C2E4BA1B6F51621FB19AAD63839714817A4C9DA648`。ARM64 构建、协议测试、10 项 CLI 测试、APK v2 签名与 16 KiB 对齐通过；aapt 核实其声明 `SYSTEM_ALERT_WINDOW`。已逐字节摘要核对 APK 中 renderer 和 agent 对应本地新构建；手机上安装的 base.apk 摘要也与此一致。清单为 `build/android/fusion-p0/pipeline11-build-manifest.json`。

更新前确认 VM 已停止，`adb install -r` 保留应用数据。随后 CLI 授权并核验悬浮窗权限，直接启动 VM，沿用 5096 MiB/4 核/1024 MiB JIT/Neptune 配置。Windows 在线后执行 `update-agent --expected-version 1.5.2 --wait 90`，得到更新任务成功及新版在线结果（`build/android/fusion-p0/usb-agent-update.log`）；客体已安装 EXE SHA256 为 `21027BDC65079CC5D2F581E4771725DDB94448DAA174EFE5B54BF068DF26280C`，与构建一致。CLI 启动 Notepad 返回用户会话 1 中的桌面 PID；窗口目录已发现真实 Notepad（`usb-launch-notepad.json`、`usb-fusion-catalog.json`）。

本轮 Android DXVK/Turnip 新增续帧测试已通过，证据为 `build/android/fusion-p0/pipeline11-device-usb.log`。它验证资源与受限绘制状态的跨进程恢复，完整 3D VM 保存仍未实现。

更新后再次实测 CLI pause/resume：1→0 正常。普通 Windows 3D 会话调用 save 仍被安全保护拒绝，测试随后恢复进程内挂起，最终 `running=true`、`pauseState=0`、`inputReady=true`（`build/android/fusion-p0/usb-lifecycle-check.json`）。这项检查确认拒绝路径保留当前现场，不能算完整 3D 保存修复。

上一台运行 VM 的退出记录为系统 `camopt_kill_event` 后 SIGKILL，未发生本轮 APK 更新。未经完整保存或正常停机，不为安装 APK 主动终止 VM；不把保存失败后的进程内暂停当成持久恢复点。
