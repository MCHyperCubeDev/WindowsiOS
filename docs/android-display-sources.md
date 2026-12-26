# Android 的 RAMFB / VirtIO 屏幕切换

虚拟机页面现在将 RAMFB 和 VirtIO 扫描输出列为独立画面来源。
有两个或更多可用来源时，画面上方显示可横向滚动的标签：

- `RAMFB`：读取固件 `etc/ramfb` 配置指向的内存。
- `VirtIO 1`：VirtIO scanout 0 的画面。
- `VirtIO 2`：VirtIO scanout 1 的画面，仅在该输出实际启用时出现。

尚未接管的 VirtIO scanout 0 可能正在借用 RAMFB 作为启动画面，
此时只列 RAMFB，避免把同一来源重复标成 GPU 屏幕。GPU 接管后，
RAMFB 仍有独立入口，可以来回切换，不再被 GPU 输出覆盖。

首次进入默认从固件画面过渡到可用的 VirtIO 输出。手动选择后保留该
偏好，不因 GPU 后续上线而切走。选中的来源暂时消失时使用其他可用
来源，重新出现后恢复选择。偏好也保存在 Activity 状态中。

切换会取消正在进行的触摸操作，立即读取新来源尺寸更新画面比例。
RAMFB 使用实际固件分辨率，不向 VirtIO 发送分辨率调整；VirtIO
继续使用原来的首选分辨率、blob、DMA-BUF 和 RESOURCE_FLUSH 流程。

## 实现与诊断

`android/native/display_sources.c` 维护一个独立的 RAMFB 显示视图，
从现有 RAMFB 配置读取像素位置和几何信息，不替换 GPU 正在使用的
framebuffer，也不撤销其资源映射。配置读取使用设备锁，设备或视图忙时
复用上次元数据，避免 UI 线程等待 GPU 绘制。

渲染器以 framebuffer 身份和代次管理缓存，所以切换到另一来源会
重新呈现。RAMFB 没有 VirtIO flush，继续检查实际像素变化；切回
VirtIO 后继续由真实 flush 驱动刷新。

`debugState` 新增：

```text
display selected=2 source=ramfb
```

原生 ID 0 / 1 分别为 VirtIO 1 / 2，ID 2 为 RAMFB。
`scripts/vm_display_debug.py --outputs` 仍分别抓取 RAMFB、
VirtIO scanout 0 和当前 Android Surface，因此可对照实际选择。
切换只选择 App 展示哪路已有画面，不改变 Windows 的会话或显示布局。
RAMFB 中的锁屏有可能是基本显示驱动的输出，也可能是遗留内容；
切到 RAMFB 不能证明 VirtIO GPU 渲染已恢复。

## 验证记录

2026-11-26：

- `scripts/test_host_io.sh` 通过，Host I/O protocols 为 0 failure(s)。
- 新增 `tests/test_display_sources.c` 已在宿主执行：检查独立像素指针、
  分辨率、RAMFB 持续变化、两种锁竞争及配置复位，不改写 GPU 状态。
- `ScreenSelectionTest` 已执行：检查自动接管、手动 RAMFB 偏好、
  两个 VirtIO 输出、消失后恢复、保存偏好及非法 ID。
- `scripts/test_display_present.sh` 已在宿主的真实 EGL/GLES 上执行生产
  `gpu_present.c`：将 Android 窗口创建适配为 pbuffer，逐像素读回核对
  60 次 RAMFB / 两路 VirtIO 切换、无 flush 的 RAMFB 写入，以及
  Surface 替换和重建。不同来源采用不同尺寸、格式和颜色，两个 VirtIO
  来源故意使用相同 generation / updates，检查缓存身份不会混用。
  此测试不模拟 Android DMA-BUF / AHardwareBuffer，不能替代手机验证。
- Android 原生代码和 Java 界面构建成功；APK 签名及 16 KiB 对齐通过。
- `android_display_sources_test` 和更新后的 `android_ui_locks_test`
  已交叉编译，尚未在手机执行。
- ADB 当前未连接，实机标签、真实 EGL 切换、触摸和前后台恢复未验收。

构建日志：`build/android/multiscreen-build.log`。
宿主测试日志：`build/host-io-multiscreen.log`。
真实 EGL 像素回读日志：`build/host-display-present.log`。
APK：`build/android/windows-arm64-multiscreen-debug.apk`。

升级前先正常关闭 Windows。引擎构建指纹已变化，旧版本保存的暂停
现场不能跨版本恢复；重新冷启动后再检查来源切换。
