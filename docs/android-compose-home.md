# Kotlin Compose 主页

主页界面位于 `android/app/src/main/java/org/windowsios/android/HomeScreen.kt`，使用 Kotlin、Jetpack Compose 与本地 miuix 控件。
`MainActivity.java` 保留文件操作、磁盘锁、挂起保护、导出生命周期及虚拟机启动逻辑，通过 `HomeUiState` 更新 Compose。

底部导航包含：

- 虚拟机：启动 Windows、运行快照、系统快照、磁盘浏览与导入导出。
- 硬件：内存、CPU、JIT、GPU 协议、刷新率、选核和 Gunyah 检查。
- 设置：悬浮窗权限、融合窗口、安装介质、固件和存储状态。

## 构建与编辑

使用 Gradle 8.13、AGP 8.13.2、Kotlin / Compose compiler 2.3.20。
`android/miuix-local` 在构建时将用户提供的 `miuix-core`、`miuix-shapes`、`miuix-ui` 的 commonMain/androidMain 源码
同步到本项目生成目录后编译，避免 Windows 外部路径引起 Kotlin 增量缓存错误，不更改库的源目录。
源码路径默认是 `~/.codex/worktrees/6a32/Creep/IdeaProjects/miuix-main`，可通过 `-PmiuixSource=...` 覆盖。
本次使用的库提交为 `eea956d960ce551b401a8c20c73ee65f1f0357f6`。
主页使用 miuix 的 Theme、Scaffold、NavigationBar、Card、BasicComponent、TextField、Button 等组件。
主页及运行快照的弹窗统一使用 `HomeDialogs.kt` 中的 miuix `OverlayDialog`，
单选为 `RadioButton`、多选为 `Checkbox`、新建磁盘容量为 `TextField`，确认按钮为 `TextButton`。
Java 只通过 `HomeDialogBuilder` 提交内容和回调，不再创建 Android View / Material 弹窗。
输入验证失败时保留弹窗，嵌套确认不会被旧弹窗的关闭操作误关。

本轮范围为主页三个标签及其直接弹窗。独立的磁盘浏览、系统快照、Gunyah、VM 运行页、
端口转发、悬浮窗口和虚拟键盘仍有原生 / Material View，未在本轮重写。
文件选择器、保存位置、悬浮窗授权页和输入法属于系统界面，继续使用 Android 提供的入口。

### 2026-11-30 弹窗迁移验收

- `MainActivity.java` 与 `LiveSnapshots.java` 不再导入或创建 `MaterialAlertDialogBuilder`、
  `AlertDialog`、`TextInputLayout`、`TextInputEditText`、`android.widget` 控件。
- GPU/刷新率选择、CPU 多选及二次确认、新建磁盘容量、导出列表及说明、导入替换、
  挂起恢复/丢弃、导出取消、错误/结果、运行快照选择及删除确认均由 miuix 弹窗承载。
- Activity 宿主显式提供 `LocalNavigationEventDispatcherOwner`，修复首次打开
  `OverlayDialog` 时缺失返回事件分发器的崩溃；返回键已在独立虚拟屏实测。
- `HomeDialogModelTest` 的 4 项测试通过：磁盘容量验证、嵌套确认、多选回调、列表跳转。
  最新 APK 构建、签名及 16 KiB 对齐检查通过，并以保留数据方式安装。
- 有线 ADB 的独立显示 12 实测了运行快照空状态、GPU 单选、CPU 多选/取消返回、
  CPU 空选校验、导出列表/二次确认和返回键。只向显示 12 发送输入，未调用电脑鼠标控制。
  没有启动 Windows，未执行磁盘创建、导出、替换或删除。
- 截图位于 `build/android/ui-snapshot-dialog.png`、`ui-gpu-dialog.png`、
  `ui-cpu-confirmation.png`、`ui-cpu-validation-final.png`、`ui-export-list.png`、
  `ui-export-confirmation.png`、`ui-dialog-back.png`。
首次构建需要从已有阿里云 Maven 仓库下载依赖，后续可使用缓存。
源文件包含浅色主页和深色硬件页的 `@Preview`。

Android Studio 的 Live Edit 用于修改受支持的 Compose 函数；须在 IDE 中启用并首次 Run 到 USB 设备。
迁移本身、依赖、类结构、Java 控制逻辑或原生库改动仍需重新构建部署。
`adb install -r` 是保留应用数据安装，不等于 Live Edit。当前命令行部署未验证 IDE Live Edit。

## 电脑独立预览

从仓库根目录运行：

```powershell
.\scripts\start_android_preview.ps1 -Port 5038 -Serial 385885c
```

脚本使用 `.cache/android/tools` 下官方 scrcpy，创建 1080×2160 / 420 dpi 的独立虚拟屏幕，并在电脑打开应用窗口。
默认使用 `--no-control`，预览窗口不向手机发送鼠标或键盘事件；启动应用明确指定新建显示编号。
可使用 `-Headless` 在后台调试而不打开电脑窗口。自动交互只使用 `adb shell input -d <display-id>`，
不向物理主屏发送输入，也不主动改变物理屏幕的电源状态。
它不更改手机锁屏设置。辅助进程为虚拟屏幕持有框架屏幕唤醒锁，
并每 20 秒续期一次 45 秒的临时 Root 内核唤醒锁，避免预览期间 CPU 休眠。
关闭窗口后释放这两个锁；辅助进程意外终止时内核锁会超时，框架锁可用
`adb -P 5038 -s 385885c shell cmd power set-wakelock release -d <display-id> SCREEN_BRIGHT_WAKE_LOCK` 释放。
系统全局睡眠键可能同时休眠虚拟屏幕；需要熄灭手机物理屏时可使用 `cmd display power-off 0`。
预览期间设备会增加耗电。
退出预览时销毁虚拟屏幕上的 UI 任务，避免应用回到手机主屏打扰使用。
此功能只负责开发预览，不能证明 Windows 客体或长期后台运行已通过验证。
