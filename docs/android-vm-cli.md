# Android 虚拟机 CLI

调试 APK 提供 ADB 命令入口，用于启动和控制虚拟机，无需界面点击或 UI 自动化。宿主脚本为 `scripts/vm_cli.py`，Android 入口只在 debug 构建中注册，要求 `android.permission.DUMP`；原生控制 Provider 另外核验调用方为 ADB shell UID。

## 连接与启动

从仓库根目录运行。默认包名为 `org.windowsios.android`，默认 ADB 服务端口为 5037；有多个设备时指定 `--serial`。正在使用安兔兔包名版本时，应始终指定实际包名：

```powershell
python scripts/vm_cli.py --package com.antutu.ABenchMark start
python scripts/vm_cli.py --package com.antutu.ABenchMark status
python scripts/vm_cli.py --package com.antutu.ABenchMark guest-status
```

USB 已插入而默认列表为空时，先检查是否有另一个 ADB 服务持有设备。本次 USB 在 5038 端口，使用 `adb -P 5038 devices -l` 可见；CLI 对应为 `python scripts/vm_cli.py --port 5038 --serial 385885c --package com.antutu.ABenchMark status`。同一轮操作沿用该端口和序列号，避免误用空的 5037 服务或旧无线连接。

`start` 直接调用专用调试启动 Activity，然后进入 VM 页面并启动后台服务，不需要点击主页按钮。未指定的配置沿用该安装包主页保存的内存、核心数、JIT、GPU 协议、选核和刷新率设置。命令发起的配置覆盖只对这次启动生效。

```powershell
python scripts/vm_cli.py start --memory 4096 --cores 4 --jit 512 --gpu neptune
python scripts/vm_cli.py start --firmware-only
python scripts/vm_cli.py start --resume-saved
```

存在保存的暂停现场时，普通冷启动会拒绝，须显式选择 `--resume-saved`。入口保留磁盘存在性、未完成快照事务、参数范围和架构检查。`accepted` 表示启动请求已提交；应继续用 `status` 核验运行状态，不能据此判断 Windows 已经登录。

## 生命周期

```powershell
python scripts/vm_cli.py pause
python scripts/vm_cli.py resume
python scripts/vm_cli.py save
python scripts/vm_cli.py power
python scripts/vm_cli.py shutdown
python scripts/vm_cli.py stop
```

`pause/resume` 控制内存中的暂停；`save` 使用现有暂停现场保存逻辑。`power` 发送虚拟电源按钮，Windows 如何响应由客体策略决定。`shutdown` 通过在线的 WinanVMAgent 请求 Windows 正常关机。`stop` 停止虚拟机引擎，用于用户明确要求停止的场景，不能代替正常关机。

## 客体应用 命令与文件

```powershell
python scripts/vm_cli.py exec --shell cmd --command "ver"
python scripts/vm_cli.py exec --file .\build\guest-check.ps1 --timeout 120
python scripts/vm_cli.py launch --command "notepad.exe"
python scripts/vm_cli.py put .\build\test.txt "C:\GpuDebug\test.txt"
python scripts/vm_cli.py update-agent
```

`exec` 支持 `cmd`、`powershell` 和登录用户会话中的 `interactive`。`launch` 使用现有 agent 的桌面程序启动能力。启动目录、权限和超时沿用 WinanVMAgent 的既有语义。失败退出码和超时会导致 CLI 以非零状态退出，并保留任务结果。

`put` 使用仅监听宿主 loopback 的临时文件服务，经 ADB reverse 和客体网关下载到 Windows。只提供随机路径对应的单个文件，完成后清理转发。目标目录须已存在；目标文件存在时会被 curl 覆盖。客体服务需在线，并且该 VM 后端能经 `10.0.2.2` 到达 Android loopback。

`update-agent` 从当前 APK 的内置资源更新已安装的 WinanVMAgent；等待到的任务结果只表示更新任务的执行结果，更新后还须用 `guest-status` 核验实际在线版本。

调试桥凭据从当前包的私有目录读取，只保留在宿主进程内存中，不写入命令行或输出。该 CLI 不要求用户手工复制 token。

虚拟机关机后可在同一入口调用既有磁盘 CLI，列分区、浏览、导入导出文件或创建目录；磁盘锁和暂停现场保护继续生效：

```powershell
python scripts/vm_cli.py --package com.antutu.ABenchMark disk partitions
python scripts/vm_cli.py --package com.antutu.ABenchMark disk ls 3 /
python scripts/vm_cli.py --package com.antutu.ABenchMark disk get 3 /test.txt .\build\test.txt
```

## 输入和画面

```powershell
python scripts/vm_cli.py key 0xe0 down
python scripts/vm_cli.py key 0x1b tap
python scripts/vm_cli.py key 0xe0 up
python scripts/vm_cli.py release-input
python scripts/vm_cli.py text "hello"
python scripts/vm_cli.py pointer 0.5 0.5 --buttons 1
python scripts/vm_cli.py pointer 0.5 0.5 --buttons 0
python scripts/vm_cli.py screen 2
python scripts/vm_cli.py capture --output .\build\cli-capture
```

键码为 USB HID usage；`tap` 会在按下结果不确定时仍尝试发送释放。`text` 当前走已有美式 HID 文本编码，Unicode 文本操作使用客体命令。坐标为 0～1，鼠标按钮位为左键 1、右键 2、中键 4。`screen` 选择当前可用显示源，常规原生 ID 为 VirtIO 1 的 0、VirtIO 2 的 1、RAMFB 的 2，以实际可用列表为准。

`capture` 调用现有显示诊断工具读取 framebuffer 与 Android Surface；无需打开截图菜单或录屏授权界面。画面可见不等于窗口采集链路已经验证。

## 融合模式 P0

```powershell
python scripts/vm_cli.py permissions
python scripts/vm_cli.py permissions --grant-overlay
python scripts/vm_cli.py fusion enable
python scripts/vm_cli.py fusion status
python scripts/vm_cli.py fusion probe
python scripts/vm_cli.py fusion disable
```

APK 声明 `SYSTEM_ALERT_WINDOW`，主页有系统授权入口，返回应用后会刷新实际授权状态。`permissions --grant-overlay` 通过已连接的 ADB shell 设置当前包的 appop，再使用应用内 `Settings.canDrawOverlays` 核验；若 ROM 拒绝该设置，命令会报告失败，仍可使用系统授权页面。

P0 默认关闭。启用后，WinanVMAgent 1.5.x 服务从宿主获取一次性凭据，服务在登录用户会话运行同一 EXE 的 `--window-session`，经本机管道回收报告，再由服务连接宿主融合端口。用户会话工作进程不持有宿主 token。

更新时可用 `update-agent --expected-version 1.5.2 --wait 90` 等待指定版本在线；更新任务返回“已安排”本身不算安装成功。当前设备部署状态见 `android-fusion-progress-20261128.md`。

`probe` 会在 Windows 登录用户桌面短暂创建一个专用双色测试窗口，尝试 WGC 连续取帧并核对红绿像素变化，同时记录前台激活结果。报告区分 API 支持和实际取帧结果。`probe_passed` 只表示该探针通过，P0 的 `ready` 始终为 false；这不代表任意应用、多窗口或安卓悬浮窗已经实现。

首批窗口目录中的 `probeIndex` 仅用于诊断，不是可供关闭、激活等操作使用的稳定窗口 ID。实际应用窗口的生命周期、受控操作与画面订阅按后续阶段接入。

## 构建

```powershell
.\scripts\build_fusion_p0.ps1 -ApplicationId com.antutu.ABenchMark
```

该脚本构建 ARM64 WinanVMAgent、执行帧协议和宿主 CLI 测试、使用现有 G 盘工具与缓存构建 APK，再验证签名及 16 KiB 对齐。它复用 `build/android/jniLibs` 中的 native 库；图形后端有改动时先构建 renderer 并同步相应库，不能只运行 APK 打包便认为包含最新图形代码。发布前的完整原生回归仍按项目原有流程执行。
