# WindowsiOS 安卓窗口融合模式工程方案

日期：2026-11-28  
状态：实施中；P0 诊断基础已接通，完整窗口融合尚未完成  
对象：当前 Android ARM64 客户端及 Windows ARM64 客体

目标是让 Windows 应用以安卓悬浮窗显示；点击最大化后进入独立的安卓应用承载页面，并在最近任务中出现对应卡片。窗口应适应手机的可用空间、旋转及键盘避让，同时保留 Windows 程序原有的运行状态。

功能统一由现有 **WinanVMAgent 服务**提供，与 Android 宿主后端协同接入安卓窗口系统。服务持有融合连接、能力协商、窗口控制和恢复逻辑；用户会话中的窗口采集与操作使用同一个 `WinanVMAgent.exe --window-session` 工作模式，由服务启动和监督。APK 与服务按配套版本交付。

截图中的 Unity 按桌面虚拟化产品的融合模式体验理解。实现围绕当前 Android 客户端与 Windows 客体窗口接口展开。

## 1 产品范围与行为

| 操作 | 设计行为 |
| --- | --- |
| 开启融合模式 | 检查登录会话、采集能力和悬浮窗权限，展示可接入的 Windows 窗口列表 |
| 选择一个应用窗口 | 显示它的画面、名称和图标，支持拖动、缩放、键鼠与触控板输入 |
| 点击安卓标题栏最大化 | 将同一个窗口切换到独立 Activity，沿用原窗口身份和运行状态 |
| 打开安卓最近任务 | 已进入独立 Activity 的 Windows 窗口各有一张任务卡片 |
| 从任务卡片返回 | 恢复对应窗口；同一窗口重复打开时复用已有任务 |
| 从全屏切回悬浮窗 | 交接显示承载权，保持 Windows 窗口运行 |
| 安卓返回 | 先收起软键盘，其次退出全屏；有悬浮窗权限时返回悬浮窗，无权限时返回应用内窗口列表；不发送应用关闭命令 |
| 点击融合窗口的关闭按钮 | 请求 Windows 正常关闭窗口；未保存提示仍须展示 |
| 从最近任务划掉卡片 | 解除该展示入口；不以回调可靠性为前提，不据此终止 Windows 应用或虚拟机 |
| 关闭全部融合视图 | Windows 继续运行，由前台通知提供返回桌面或停止虚拟机入口 |
| 退出融合模式 | 释放融合视图和输入状态，恢复常规虚拟机桌面入口 |

“安卓最大化”是承载视图铺满手机可用区域；“Windows 最大化”是客体窗口占满其所属显示器。两者分别处理，不将 Android 最大化按钮直接等同于 `ShowWindow(SW_MAXIMIZE)`。

首版目标为一个交互焦点、最多两个同时可见的融合窗口；窗口列表不等于同时采集列表。多窗口扩容到四个需要先通过性能预算。所有任务仍属于 WindowsiOS 的同一个 Android 包，不把每个 Windows 程序包装成独立安装的 APK。

截图需求与交付对应：

| 需求 | 设计位置 | 完成证据 |
| --- | --- | --- |
| R1 通过 WinanVMAgent 服务将客体窗口接入安卓 | 第 3、4、8 节 | 现有服务与后端完成能力协商，传送真实窗口画面并执行窗口命令；服务或会话重连后恢复正确窗口 |
| R2 使用安卓悬浮窗展示 | 第 5.1 节 | Windows 窗口悬浮在其他安卓应用之上，可拖动、缩放；拒绝或撤销权限有可用退路 |
| R3 适应手机尺寸与缩放 | 第 6 节 | 横竖屏、键盘避让及三种尺寸策略通过显示和输入坐标验收 |
| R4 最大化为应用全屏并显示任务卡片 | 第 5.2 节 | 两个窗口可分别进入全屏并出现在最近任务，重复打开不生成重复卡片 |
| R5 完成后端与安卓客户端接入 | 第 2、9、10 节 | 构建交付包含更新的 WinanVMAgent.exe、宿主后端和 APK，支持版本协商与功能开关，并通过原桌面路径回归 |

表中的完成证据是功能开发的验收要求，不能用方案文件存在代替。当前实施与实际部署情况见 [阶段进度](android-fusion-progress-20261128.md)；本文继续作为完整范围和验收依据。

## 2 当前项目可复用的基础

以下结论来自 2026-11-28 对工作区源码的检查，不代表手机上的已安装版本已经具备相同行为。

| 当前文件 | 可复用基础 | 必要变化 |
| --- | --- | --- |
| `tools/guest-agent/WinanVMAgent.c` | 原生 ARM64 服务、交互用户令牌、桌面程序启动、自更新 | 增加服务内融合模块、连接监督与同一 EXE 的 `--window-session` 入口 |
| `tools/guest-agent/clipboard.h` | 已有用户会话助手与 Job Object 生命周期模式 | 复用进程监督模式，新增窗口会话工作进程，独立管理其状态 |
| `android/app/src/main/java/org/windowsios/android/VmService.java` | `:vm` 进程中的前台服务，持有 VM、音频和调试桥 | 管理融合会话与全部展示入口的存活状态 |
| `android/app/src/main/java/org/windowsios/android/GuestDebugServer.java` | token、固定客体网关、agent 分发与在线状态 | 保留安装与诊断用途，持续画面传输使用独立通道 |
| `android/app/src/main/java/org/windowsios/android/VmActivity.java` | 触摸、键盘、显示源选择和前后台释放输入 | 将页面可见性与 VM 存活分离，避免旧页面清理影响新展示者 |
| `android/app/src/main/java/org/windowsios/android/VmNative.java` | 桌面显示、全局输入、原生 Surface 接口 | 保留桌面路径，新增窗口显示路径 |
| `android/native/android_vm.c` | 当前原生显示器持有单个 `ANativeWindow` | 不让多个融合视图竞争现有全局 Surface |
| `android/app/src/main/AndroidManifest.xml` | `minSdk=28`、`targetSdk=35`、`specialUse` 前台服务 | 新增悬浮窗权限、普通文档 Activity 和 overlay 服务 |
| `scripts/build_windows_guest_agent.ps1` | ARM64 C agent 构建打包链 | 将 C++ 窗口采集对象链接进 WinanVMAgent.exe，沿用已有安装与更新分发 |

两个与架构直接有关的问题：

1. `GuestDebugServer.acceptLoop()` 在接受连接后同步处理请求。持续传帧或长时间窗口事件订阅不能直接占用这个循环，否则会阻塞心跳、剪贴板和调试请求。
2. `VmActivity.onStop()` 会停绘制、释放输入并将全局可见性置为 false；`onDestroy()` 会清空原生 Surface。融合模式需要按展示者身份、代次和引用管理资源，不能把新的承载窗口套进旧页面生命周期。

`GunyahActivity` 走独立的实验性后端与 RFB 路线。第一阶段以当前 `VmService` 管理的自研后端为目标；Gunyah 的宿主网络、服务托管和生命周期接入另行验收，不据相同客体 agent 推断已经兼容。

## 3 总体架构

```mermaid
flowchart TB
    subgraph Guest["Windows 客体"]
        Apps["Windows 应用与对话框"]
        Service["WinanVMAgent 服务与融合模块"]
        Helper["同一 WinanVMAgent.exe 的 window-session 模式"]
        Apps -->|"窗口事件与画面"| Helper
        Service <-->|"受控本机 IPC 与会话监督"| Helper
    end
    subgraph Host["Android 客户端"]
        Vm["VmService 与虚拟机"]
        Bridge["宿主后端 FusionBridge 控制和画面通道"]
        Session["FusionSession 窗口状态与输入仲裁"]
        Overlay["悬浮窗"]
        Activity["每窗口独立 Activity"]
        Task["安卓最近任务卡片"]
        Vm --> Bridge
        Bridge <--> Session
        Session <--> Overlay
        Session <--> Activity
        Activity --> Task
    end
    Service <-->|"已认证的客体到宿主连接"| Bridge
```

采用“WinanVMAgent 服务提供能力，宿主后端管理接入，安卓系统承载窗口”的结构。Windows 仍负责程序运行、窗口关系、原始绘制和系统输入语义；Android 负责手机上的窗口外壳、最近任务、手势和软键盘。窗口工作进程只与服务交换本机消息，后端的融合连接统一终止于 WinanVMAgent 服务。

第一版使用现有虚拟网络，不新增内核驱动。控制与画面分别使用独立连接和队列，由 WinanVMAgent 服务主动连接宿主后端，避免给客体开放入站服务。独立通道不等于数据不经过虚拟网卡：传帧仍会消耗 JIT、客体网络栈、libslirp 和宿主 CPU。

### 3.1 WinanVMAgent 服务与用户会话工作模式

继续使用已安装的 WinanVMAgent 服务名和 `WinanVMAgent.exe`。在现有 `tools/guest-agent/` 中新增融合模块；窗口采集部分采用原生 ARM64 C++ 与 Windows SDK，候选为 C++/WinRT 的 Windows Graphics Capture。现有 C 服务代码通过窄 C ABI 调用 C++ 模块，在同一个 EXE 中增加 `--window-session` 工作模式。

服务职责：

- 作为宿主后端的唯一融合协议对端，完成认证、能力协商、心跳、订阅和断线恢复。
- 在当前登录用户会话启动同一 EXE 的 `--window-session`，沿用已有交互用户令牌及 Job Object 生命周期模式。
- 维护当前会话 epoch、窗口目录快照与操作结果缓存，将结构化控制交给对应用户会话。
- 转发有界的画面与事件，防止帧流阻塞现有命令、遥测和剪贴板工作。
- 在停止、更新、锁屏或注销时撤销输入资格，终止旧工作进程与订阅；恢复后重新建立窗口目录。

窗口工作进程在当前已登录用户会话运行，通过受 ACL 保护的本机命名管道与服务交换控制和帧数据；它不持有宿主后端 token，也不另建客体到宿主连接。服务核验连接者的实际进程和用户会话，不能仅凭管道名称或客户端提交的 PID 建立信任。第一版限制一个活动控制台用户；会话变化会废止旧窗口身份。

工作进程职责：

- 枚举顶层窗口，结合可见性、owner、cloaking、样式和会话过滤系统窗口；不能仅用“标题非空”判断是否为应用。
- 通过 `SetWinEventHook` 接收创建、销毁、位置、前台和名称变化；回调只排队，枚举、采集和编码在工作线程执行。
- 以低频完整快照校正遗漏事件。窗口查询超时或目标无响应时不阻塞全部窗口。
- 管理正常关闭、恢复、调整尺寸与焦点申请，并返回实际结果。
- 对主窗口、owned 对话框、菜单和工具窗口建立关系。它们不是一律独立的安卓任务。
- 跟踪进程创建时间和窗口生命周期，防止 HWND/PID 重用后将旧操作发到新应用。

### 3.2 宿主后端的融合接入

宿主后端在 `VmService` 运行期间提供 `FusionBridge`，负责接入 WinanVMAgent 服务、校验消息、分发画面和仲裁输入。融合功能不能依赖用户打开“调试台”页面才工作，也不通过 CMD / PowerShell 任务队列执行逐帧窗口操作。

| 层次 | 输入 | 处理与输出 |
| --- | --- | --- |
| 服务连接 | WinanVMAgent 的 `HELLO`、能力和会话状态 | 绑定当前 VM 身份，生成融合会话，公布支持的采集和输入能力 |
| 窗口目录 | 服务上报的完整快照及事件 | 建立后端窗口模型，通知客户端增加、更新或移除视图 |
| 画面 | 服务转发的完整帧、变化块或视频包 | 校验尺寸和代次，按订阅送到对应视图，控制内存及背压 |
| 窗口操作 | 客户端的激活、调整尺寸、关闭请求 | 经服务转发到用户会话，等待实际结果后更新模型 |
| 输入 | 当前展示者的触摸、键鼠与文本提交 | 校验焦点所有权和几何代次，协调客体窗口激活与虚拟 HID 输入 |
| 生命周期 | 服务断连、会话变化、VM 暂停或停止 | 撤销输入、暂停画面、提示连接状态，恢复后以完整快照重建 |

后端能力状态至少区分：`agent_offline`、`upgrade_required`、`no_user_session`、`capture_unavailable`、`ready`。客户端依据实时握手结果开放融合入口，不能只根据 APK 版本或服务在线心跳判定窗口功能已经可用。

### 3.3 Android 会话与展示

新增 `FusionSession`，由 `VmService` 持有，统一维护窗口目录、订阅、输入焦点和展示所有权。第一版把 `FusionWindowActivity`、`FusionOverlayService` 与现有 VM 放在 `:vm` 进程，避免为画面逐帧增加 Binder 拷贝；接受 VM 崩溃会影响这些视图的既有进程边界。

Overlay 服务负责悬浮窗 View，不启动第二台 VM。前台常驻与停止动作继续归 `VmService`。每个渲染器接收窗口帧，不调用 `VmNative.surface()` 抢占桌面显示器。

以 `presenterId + presenterGeneration` 管理 Surface 的 attach/detach。旧 Activity 的销毁只释放它自己的显示所有权，不清空后来接管的 Surface。将当前 `VmService.visible` 单布尔值改为展示者登记，并分别判断：

- 是否存在 Activity 或悬浮窗展示者；
- 是否允许输入和读取剪贴板；
- 是否需要保持 VM 运行；
- VM 已结束时何时可以清理 `:vm` 进程。

悬浮窗可见不能直接当作剪贴板读取资格。现有剪贴板同步仍须按 Android 的真实焦点与访问限制工作。

## 4 窗口画面与性能路线

### 4.1 先确认采集能力

Windows Graphics Capture 支持按 HWND 创建捕获目标，但依赖可用的捕获能力与 Direct3D 设备，应先检查 `GraphicsCaptureSession.IsSupported()`，并实测帧池和真实内容更新。[外部依据 1、2]

阶段 P0 必须在项目的真实 Windows ARM64 客体和当前 GPU 驱动上测量：

- GDI、WinUI、Chromium/Electron 三类窗口是否能持续取到变化的帧；
- 遮挡、缩放、窗口跨屏和边界外区域的行为；
- 窗口最小化、隐藏、DWM 状态改变和设备丢失后的行为；
- 捕获分辨率、CPU/GPU 开销及同负载下的 VM 速度变化；
- 对话框、菜单及弹出层是否需要单独捕获。

API 可调用、D3D 设备创建成功、截图有内容三者都不能单独证明持续融合显示成立。

### 4.2 逐步增加传输能力

| 阶段 | 画面方式 | 用途与约束 |
| --- | --- | --- |
| 验证闭环 | 限制采集尺寸、帧率，发送完整 BGRA 帧 | 单窗口和诊断用途，限制为约 960×540、10 fps 起步，按实测调整 |
| 可用版本 | 应用层分块差分，无损压缩变化块，周期性完整帧 | 面向文本和办公；差分比较与压缩耗时必须计入采集成本 |
| 性能扩展 | 客体硬件编码能力探测，通过后接入 H.264 与 Android MediaCodec | 视频或高变化画面；软件编码若拖慢 JIT，则保留低帧率模式 |
| 后续优化 | 经测量证明网络或拷贝为瓶颈后，再评估共享内存传输 | 需要专门的内存映射、客体访问及同步设计，单独立项 |

原始 1280×720、BGRA、30 fps 的像素量为：

```text
1280 × 720 × 4 × 30 = 110,592,000 bytes/s ≈ 105.5 MiB/s
```

因此完整帧只用于受限验证，不能直接作为多个窗口的稳定版本。

跨客体和 Android 的 D3D 纹理不能直接按同一进程的纹理处理；当前 AHB / DMA-BUF 桌面呈现链路也不能据此直接复用为任意 HWND 的零拷贝传输。首版明确接受像素读回与上传，其成本在 P0 和 P2 决策。

队列设计：

- 控制与输入队列有界，按下/释放、关闭等控制不能被帧流淹没。
- 渲染端只保留必要的最新帧，不无限积压。
- 独立完整帧可以丢旧帧；差分帧的 `baseFrameId` 必须仍有效，缺失后请求完整帧。
- 有预测依赖的视频不能任意丢弃已编码参考帧；拥塞时在编码前降采样，必要时请求关键帧重新同步。
- 尺寸或流代次改变时，清空旧帧、旧输入映射和旧解码状态。

## 5 安卓悬浮窗与独立任务

### 5.1 悬浮窗

使用 `WindowManager` 与 `TYPE_APPLICATION_OVERLAY`，由用户在系统设置授予 `SYSTEM_ALERT_WINDOW`。这类窗口显示在普通 Activity 上方，但不具有覆盖所有系统界面的能力；系统仍可调整其位置、大小或可见性。[外部依据 3]

实现原则：

- 无权限时仍允许全屏 Activity 使用，不将整个融合功能锁死。
- 先在用户可见的页面启动 VM 和融合服务，再创建悬浮窗；不能假设有悬浮窗权限就可以随时从后台启动前台服务。[外部依据 5]
- 非输入状态采用不抢键盘焦点的窗口配置，用户进入文本输入时只给当前窗口申请焦点和 IME。
- 窗口外区域正常交给 Android；不放置整屏透明触摸层。
- 收拢到边缘、退出文本输入、切应用或断连时清理已按下的键鼠状态。
- 锁屏或敏感系统页面时撤去交互；权限被撤销时迁移到应用内展示。

### 5.2 全屏和任务卡片

新增普通 `FusionWindowActivity`，配置 `launchMode="standard"`、`documentLaunchMode="intoExisting"`、`exported="false"`。使用包含 `vmId / sessionEpoch / windowId` 的唯一 data URI 区分窗口。

采用文档任务时，Android 根据组件和 Intent data 区分任务；同一窗口复用已有任务，不同窗口建立独立任务。不对所有启动无条件添加 `FLAG_ACTIVITY_MULTIPLE_TASK`，避免重复卡片。现有 `VmActivity` 的 `singleTask` 不适合直接复用为每窗口任务容器。[外部依据 4]

任务描述拟用应用标题、图标和 VM 标识；颜色、分组与快照最终表现按目标 ROM 验收。后台新出现的 Windows 窗口先记入目录并通知用户，不为它自动抢占 Android 前台。

悬浮窗进入全屏的交接顺序：

1. 为同一窗口建立或复用文档任务，保留原画面。
2. 新 Activity 绑定会话并取得首帧。
3. 交接展示所有权和输入焦点，移除旧 overlay。
4. 创建失败时保留旧视图；切回悬浮窗采用相同交接机制。

全屏切回时重新检查悬浮窗权限。若权限已撤销或 overlay 创建失败，保持当前全屏页面，提供应用内窗口列表入口；不得先销毁全屏再等待悬浮窗创建。

最近任务的划掉动作只改变展示入口，不以 `onDestroy()` 或 `onTaskRemoved()` 必定执行为前提。后台资源根据订阅和心跳自动回收。只有用户明确点“关闭 Windows 窗口”才发出正常关闭请求；停止虚拟机仍是单独操作。

## 6 手机尺寸与输入适配

### 6.1 三种尺寸策略

| 策略 | 行为 | 适用情况 |
| --- | --- | --- |
| 实际调整窗口 | 请求客体调整外框或客户区，收到实际矩形后再提交新映射 | 能在当前 Windows 工作区范围内调整的程序 |
| 等比适配 | 保持源像素比例，完整显示，可留边 | 默认兼容策略 |
| 阅读与局部放大 | 保持较大的 Windows 布局，允许缩放、平移或触控板导航 | 应用最小宽度大于手机可用逻辑宽度 |

“适配手机”不承诺把任意桌面软件变成手机原生排版。首版不全局修改 Windows DPI，不在不同应用之间反复切换整台 VM 的分辨率。

竖屏目标尺寸可能超出客体显示器的工作区。P0 探测窗口超出工作区后的采集和输入行为；在未证明可用前，真实调整只在当前客体工作区内进行，额外空间需求使用缩放与平移。后续可把专用竖屏显示器作为独立能力接入，不能将已有 scanout 数量等同于已具备的虚拟显示器驱动能力。

明确区分 Android dp、Android View px、Windows 逻辑坐标和 Windows 物理像素。助手尽早声明适当的 DPI awareness；协议统一使用客体物理像素，记录窗口外框、客户区、实际捕获裁剪框和 DPI。

View 到客体坐标使用随尺寸代次更新的逆变换：

```text
guestPoint = inverse(viewTransform) × viewPoint
```

变换同时包含 letterbox 留边、裁剪、阅读模式平移及比例。黑边区域不产生客体点击。发出 resize 请求后，必须以客体回报的实际尺寸为准。

### 6.2 焦点与输入

一个 Windows 交互桌面只分配一个融合输入所有者。用户点击另一个融合窗口时：

1. 释放上一个所有者的按键与鼠标按下状态。
2. 申请目标窗口或其活动模态对话框成为客体前台。
3. 检查实际前台与目标关系，回传成功后才接受输入。
4. 将视图坐标转换为客体物理像素，发送单调序号的输入。

`SetForegroundWindow` 受系统限制，可能失败；不能把调用本身当作成功。`SendInput` 进入系统输入流并受 UIPI 限制，低完整性助手不能可靠操作更高完整性目标。[外部依据 6、7]

首版验收普通权限应用。提权程序、UAC 安全桌面、锁屏及焦点申请失败时停止注入，提示回到完整桌面处理，不自动把整个融合助手提升为高权限。

鼠标和外接键盘优先复用现有虚拟 HID 路径，但必须由 `FusionSession` 独占仲裁；不得同时保留完整桌面的另一套无仲裁输入。字符提交可由助手处理 Unicode 文本，按键快捷键仍走扫描码或 HID。

中文输入采用 Android `InputConnection`：本地显示 composing，提交后发送有操作 ID 的文本。第一版明确验证中文、emoji、删除、选区与多行；完整 TSF 组合态、密码框和应用自定义编辑器属于兼容测试，不能把贴入字符串视为完整 IME 集成。

失焦、切换窗口、Surface 销毁、心跳超时、旋转、连接重建时都要触发释放流程。释放采用主通道的高优先级命令及宿主本地状态清理；不能只依赖断开的网络发送最后一个 key-up。

## 7 对话框 菜单与窗口状态

逻辑应用视图由一个主窗口和必要的 owned 弹出窗口构成，关系不只按 PID 推断；多进程浏览器和多文档应用不能全部合并成一个任务。

首版必须处理“记事本关闭后出现是否保存”和“文件打开对话框”。对这些窗口单独捕获后按客体相对坐标合成；活动模态框独占该逻辑视图的输入。菜单、阴影和 tooltip 需要独立兼容清单。

无法完整捕获的弹出层应明确提供“在完整桌面处理”，不能显示看似正常但无法操作的主窗口。P0 的桌面裁剪只作为受遮挡限制的诊断退路，不当作通用融合捕获方案。

分别保存四类状态：

```text
guestWindowState = normal | maximized | minimized | destroyed
presentationState = overlay | activity | detached
subscriptionState = idle | capturing | reconnecting | suspended
inputState = inactive | acquiring | active
```

安卓收起视图或进入后台时，优先暂停订阅，不主动最小化 Windows 窗口。客体自身最小化后显示缓存缩略图，恢复时显式执行还原并重新取帧；不依赖最小化窗口仍会持续绘制。

## 8 通信协议和边界

WinanVMAgent 服务与宿主后端采用版本化长度前缀消息，控制载荷为 UTF-8 JSON，画面为二进制。控制和画面连接分别握手。用户会话工作进程通过本机 IPC 接入服务，不对外开放独立网络端点。不要把持续像素 Base64 封装进现有 JSON 调试接口。

共享消息身份：

```text
protocolVersion
vmId
sessionEpoch
windowId
windowGeneration
streamGeneration
geometryGeneration
messageSequence
```

`windowId` 为窗口工作进程分配、由服务按会话登记的不透明 ID。HWND、PID 及进程创建时间只在客体侧校验，不作为 Android 可以任意提交的窗口句柄。服务或窗口工作进程重启、用户会话变化时更换 `sessionEpoch`；宿主后端拒绝旧 epoch 的窗口操作和帧数据。

最小消息集：

| 类别 | 消息 |
| --- | --- |
| 建连 | `HELLO`、`CAPABILITIES`、`HEARTBEAT`、`ERROR` |
| 窗口目录 | `WINDOW_SNAPSHOT`、`WINDOW_CREATED`、`WINDOW_CHANGED`、`WINDOW_DESTROYED` |
| 操作 | `ACTIVATE`、`SET_BOUNDS`、`REQUEST_CLOSE`、`RESTORE` |
| 输入 | `POINTER`、`KEY`、`TEXT_COMMIT`、`RELEASE_INPUT` |
| 订阅 | `SUBSCRIBE`、`UNSUBSCRIBE`、`REQUEST_FULL_FRAME` |
| 画面 | `FRAME_CONFIG`、`FRAME_FULL`、`FRAME_TILES`，后续增加 `VIDEO_PACKET` |
| 回应 | `ACK`，包含 operationId、实际状态、错误码和对应代次 |

关闭和文本提交等非幂等操作不能在重连后盲目重发。服务与工作进程按 operationId 关联执行和确认，服务在同一 epoch 内维护有限操作结果缓存；epoch 改变则查询状态后再决定。若命令可能在崩溃前执行但未记下结果，报告结果未知，不承诺跨崩溃 exactly-once。

对端输入均设上限：单帧长度、width×height×stride 的溢出、矩形越界、块数量、窗口数量、标题长度和队列深度。根据握手后的预算拒绝过大分配。

安全接入：

- 在 P0 验证 `10.0.2.2` 到宿主 loopback listener 的可达性，优先仅监听 loopback。
- 融合使用仅供 WinanVMAgent 服务与后端持有的短期 token，不继承调试桥的局域网监听与任意命令权限；用户会话工作进程不读取这些凭据。
- 若目标后端要求非 loopback 监听，必须先加入认证加密并验证访问边界，不直接退回明文全网卡监听。
- 本地命名管道按当前登录用户和服务账号限制访问；核验工作进程身份，窗口工作进程只接收结构化窗口命令。服务对来自普通用户工作进程的帧与元数据同样执行边界校验，不因本机 IPC 就信任其长度或句柄。
- 不记录画面正文、键盘正文和凭据；窗口标题只在必要的诊断模式记录。
- 锁屏、注销、token 撤销和协议不匹配时停止订阅与输入。

## 9 拟修改的工程位置

下列为规划路径，目前不创建实现骨架。

| 位置 | 工作内容 |
| --- | --- |
| `tools/guest-agent/WinanVMAgent.c` | 增加融合工作线程、窗口会话监督、`--window-session` 分派与版本协商 |
| `tools/guest-agent/window_session.cpp` 与同级窄接口头文件 | 同一 EXE 的用户会话工作模式：窗口目录、WGC、输入处理及本机 IPC |
| `tools/guest-agent/fusion_protocol.c` 与同级头文件 | 服务到后端的结构化协议、本机消息校验、有界转发及操作确认 |
| `scripts/build_windows_guest_agent.ps1` | 分别编译 C 服务与 C++ 窗口模块，统一运行库后链接为 WinanVMAgent.exe，沿用 APK 分发与服务自更新 |
| `android/app/src/main/java/org/windowsios/android/FusionSession.java` | 窗口状态、所有权、输入仲裁、断线恢复 |
| `android/app/src/main/java/org/windowsios/android/FusionBridge.java` | 独立连接、鉴权、协议和有界队列 |
| `android/app/src/main/java/org/windowsios/android/FusionWindowActivity.java` | 每窗口文档任务、全屏、软键盘和状态重建 |
| `android/app/src/main/java/org/windowsios/android/FusionOverlayService.java` | overlay 创建、拖动、尺寸和显示交接 |
| `android/app/src/main/java/org/windowsios/android/FusionWindowView.java` | 公用的画面显示和输入坐标转换 |
| `android/app/src/main/java/org/windowsios/android/VmService.java` | VM 运行所有权、窗口会话持有与停止流程 |
| `android/app/src/main/java/org/windowsios/android/VmActivity.java` | 融合入口、展示者登记、旧页面生命周期兼容 |
| `android/app/src/main/AndroidManifest.xml` | 权限、内部 Activity 与服务声明 |
| `tests/` | 协议边界、状态恢复、坐标变换、任务身份和输入释放验证 |
| `scripts/` | 客体采集探针、设备联调及性能证据采集 |

初始完整帧显示可使用 Android Bitmap/Canvas，达到帧上传或绘制瓶颈后增加 GLES 呈现。不要为了未来的编码方案提前重构全部桌面 renderer。

安装与升级沿用现有 WinanVMAgent 服务链路。更新前停止窗口工作进程，更新同一个 EXE；服务恢复后先协商能力，再恢复融合订阅。旧服务仍可提供其已有调试功能，后端将窗口能力标记为 `upgrade_required`。构建与升级验证需同时覆盖原有 `--clipboard-session`、遥测、自更新和新增 `--window-session`，防止集成融合模块后破坏原服务功能。

## 10 实施顺序与交付

工期为一名熟悉项目的工程师全职开发、能持续获得目标手机和可恢复 Windows 测试镜像的粗估。正常路径约 35～55 人日，即 7～11 个工作周；不是实施承诺。若 P0 暴露驱动能力缺失，必须重新估算，不能把驱动开发塞进后续界面排期。

| 阶段 | 粗估人日 | 交付物 | 进入下一阶段的条件 |
| --- | --- | --- | --- |
| P0 可行性验证 | 3～5 | 同一 EXE 的窗口会话探针、服务与后端握手、本机 IPC、采集和焦点实验及报告 | 当前真实客体至少支持普通窗口连续采集与可靠单焦点输入，服务可统一提供能力 |
| P1 单窗口闭环 | 5～7 | WinanVMAgent 融合模块、窗口工作模式、后端认证连接、单窗口应用内画面和输入 | 记事本等程序可以编辑、调整尺寸、正常关闭并经服务重连恢复 |
| P2 悬浮窗和任务 | 8～12 | overlay、独立 Activity、任务身份、首帧交接 | 两窗口互切、最近任务恢复、划掉卡片不误停 VM |
| P3 手机适配 | 5～8 | 缩放平移、旋转、IME、实际窗口尺寸与焦点反馈 | 常见 DPI、横竖屏和键盘情况下点击及文本正确 |
| P4 弹窗和性能 | 8～12 | owned 对话框、差分传输、空闲降频、资源预算 | 文件对话框与保存提示可操作，达到选定设备性能门槛 |
| P5 稳定性和发布 | 5～8 | 故障恢复、回归矩阵、可关闭的功能开关、兼容性说明 | 实机长时间运行、失败降级及桌面路径回归通过 |

P0 若 WGC 不可用或代价过高，先停止完整融合开发，保留一份可复现的限制报告。可选择继续交付“单应用桌面裁剪”的受限模式，或单独投入客体 GPU/捕获能力修复；不能将受限裁剪模式标记为完整无缝窗口融合。

## 11 验收矩阵

功能验收必须在真实手机和 Windows ARM64 客体执行。宿主单元测试、交叉编译和截图不能替代窗口交互验收。

| 类别 | 必测场景 | 通过标准 |
| --- | --- | --- |
| 窗口身份 | 同进程多窗口、同名窗口、关闭重开、HWND 重用 | 操作、画面和任务卡片不串窗 |
| 任务 | 连续十次悬浮窗/全屏切换、重复打开、后台恢复 | 同一窗口无重复卡片，状态保持 |
| 生命周期 | 旧 Activity 延迟销毁、新 Surface 接管、overlay 撤权 | 新展示者不被旧清理误伤，能迁移到应用内视图 |
| 输入 | Ctrl/Alt/Shift 按住后切窗、断线、转屏 | 无残留按键或鼠标拖动，不误输入到其他应用 |
| 焦点 | 客体焦点获取失败、模态窗口、提权应用 | 失败时停止注入并给出可恢复入口 |
| 文本 | 中文、emoji、多行、删除、选择与快捷键 | 提交不重复、不丢字；不支持的编辑器有兼容说明 |
| 弹窗 | 未保存提示、打开/另存为、右键菜单 | 主窗不遮住必要对话框；不支持场景能回完整桌面 |
| 显示 | 旋转、显示缩放、软键盘、窗口最小尺寸 | 保持比例；固定几何下映射误差每轴不超过 2 个客体物理像素，黑边不产生点击，尺寸交接期间不注入旧映射输入 |
| 服务集成 | 仅安装或更新 WinanVMAgent 服务，启动或停止融合；旧版服务连接新版后端 | 同一 EXE 提供融合工作模式，关闭调试页面仍可融合；能力不足明确标记，服务停止后无遗留工作进程 |
| 重连 | 服务重启、窗口工作进程重启、VM 暂停恢复、注销再登录 | 清理旧 epoch，重建目录，不向旧窗口发送命令 |
| 后台 | 划掉卡片、关闭全部视图、系统清理进程 | 不因视图关闭主动断电；进程消失后不展示假在线状态 |
| 安全 | 无 token、过期 token、超长帧、坏 stride、越界块 | 拒绝请求，内存与日志可控，进程不崩溃 |
| 回归 | 原桌面、RAMFB/VirtIO 切换、剪贴板、音频、暂停；agent 遥测、任务与自更新 | 关闭融合模式后既有路径仍可使用，融合传帧不饿死原 agent 通道 |

性能门槛是待 P0 基线校准的首版目标：

- 单窗口按 1280×720 或更低实际采集尺寸、办公负载，目标稳定 30 fps；达不到时明确公布设备与质量档位。
- 两窗口同时可见，焦点窗口目标 30 fps，非焦点窗口允许 5～15 fps；不可见窗口停止持续采集，保留必要缩略图。
- 本地端到端输入至可见响应目标 P95 不超过 120 ms，测量须覆盖客体响应、采集、传输与 Android 提交；跨系统时钟先做偏移估计或用外部录像。
- 两窗口附加内存初始预算为 Android 侧 64 MiB、客体侧服务融合模块与窗口工作进程合计 128 MiB，分别记录峰值、IPC 转发和图形分配，超过预算则限制窗口数或分辨率。
- 连续运行 60 分钟、完成至少 50 次窗口承载切换，不崩溃、不出现持续内存增长、不发生卡键。
- 静止桌面连续 30 秒不持续传输完整帧，记录采集/压缩/网络 CPU；同时记录温度与降频。

统计至少包括窗口数、实际采集尺寸、采集帧率、读回耗时、编码耗时、发送字节、队列深度、丢帧/重同步次数、解码和上传耗时、焦点失败、重连次数及资源峰值。

尺寸与输入的确定性验证采用至少 5×5 的客体标靶网格，覆盖窗口中心、四边和角点；分别在横屏、竖屏、IME 展开、等比留边、放大平移及不同 Windows DPI 下记录注入坐标。这里的 2 像素标准衡量坐标映射，不用手指触点误差代替。另用真实触控操作验证手势、焦点和点击目标。

每个阶段保留可复查交付：P0 探针输出和能力报告；P1～P4 源码、构建日志、APK 与 WinanVMAgent.exe 版本/哈希、服务到后端的能力握手结果、实机操作录像和对应测试结果；P5 完整验收矩阵、已知兼容限制及关闭融合功能后的桌面回归结果。所有运行证据注明手机型号、Android 版本、客体 Windows 版本、GPU 驱动版本和测试提交或源码快照身份。

## 12 技术依据

以下为平台约束的官方资料。架构、阶段和预算是本方案的工程设计，不能从官方 API 存在推导成当前 VM 已通过验证。

1. Microsoft Learn，`IGraphicsCaptureItemInterop::CreateForWindow`：按 HWND 创建窗口捕获目标。

   `https://learn.microsoft.com/en-us/windows/win32/api/windows.graphics.capture.interop/nf-windows-graphics-capture-interop-igraphicscaptureiteminterop-createforwindow`

2. Microsoft Learn，`Screen capture`：能力检测、D3D 帧池、帧生命周期及尺寸/设备变化处理。

   `https://learn.microsoft.com/en-us/windows/apps/develop/media-authoring-processing/screen-capture`

3. Android Developers，`WindowManager.LayoutParams`，`TYPE_APPLICATION_OVERLAY`：权限、显示层级与系统可调整行为。

   `https://developer.android.com/reference/android/view/WindowManager.LayoutParams#TYPE_APPLICATION_OVERLAY`

4. Android Developers，`Recents screen`：文档任务、Intent data 匹配、`standard` 启动模式与重复任务控制。

   `https://developer.android.com/guide/components/activities/recents`

5. Android Developers，`Behavior changes: Apps targeting Android 15 or higher`：悬浮窗权限相关的前台服务后台启动豁免收紧。

   `https://developer.android.com/about/versions/15/behavior-changes-15`

6. Microsoft Learn，`SendInput`：系统输入流、按键状态与 UIPI 限制。

   `https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-sendinput`

7. Microsoft Learn，`SetForegroundWindow`：前台激活条件与失败可能。

   `https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setforegroundwindow`
