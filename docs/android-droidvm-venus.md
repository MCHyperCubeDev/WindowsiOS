# Android：DroidVM / Venus 协议接入

## 2026-11-25：普通 3D 资源显示回读

性能报告中 VirGL2 上下文及 3D 提交已成功，但 `SET_SCANOUT (0x0103)` 返回 `INVALID_PARAMETER (0x1205)`，输出仍停留在 RAMFB。宿主原先只接受带 CPU shadow 的 2D 资源；`RESOURCE_CREATE_3D` 没有保存资源尺寸、格式，也没有对应的像素回读路径。

现在普通 3D 资源保存创建元数据，在绑定时检查显示矩形，并延迟分配宿主像素缓冲。`RESOURCE_FLUSH` 通过 `virgl_renderer_transfer_read_iov`、显式目标 iovec 和深度为 1 的 box 读取真实 GPU 纹理，再发布到显示层。不要求纹理可被 blob map，不使用 guest backing 代替 GPU 绘制结果；带 guest backing 的 3D 资源也走这条路径。

回读失败返回错误并保留上一帧，下一次 flush 可以重试。两个输出分别保存裁剪区域，每个资源每次 flush 只回读一次；禁用、释放和复位先断开显示引用，再释放像素缓冲。RAMFB 启动菜单继续显示到第一个成功刷新的 VirtIO 帧。

采样对话框新增“绑定显示输出”“3D 像素回读”阶段，以及回读成功数、失败数、最近资源 ID 和返回值。这条 CPU 回读路径用于补齐显示正确性，仍有 GPU 到 CPU 的复制开销。协议测试不能证明 Windows D3D11/D3D12 绘制、真实手机格式转换或桌面稳定性已通过。

2026-11-24。本轮接入 DroidVM Windows UMD 支持的 **Venus（capset 4）** 通道，使用现有 Android 适配后的 virglrenderer 中的真实 Venus 解码器。没有移植 crosvm CPU 引擎，也没有把 DRM/MSM/KGSL native-context 冒充为已完成。

## 已接通

- 首页 GPU 协议选择，保存 `venus` / `neptune`，下次启动生效；Intent → Service → JNI → `HV_GPU_PROTOCOL` → renderer 初始化全程接线。
- Venus 必须通过 wire-format / blob-0 能力检查。Venus 模式额外尝试启动 EGL/GLES 的 VirGL2（capset 2），成功才公布。Windows DroidVM KMD 用 VirGL2 创建 GDI 和系统图形上下文，应用的 Vulkan 通道仍使用 Venus（capset 4）。
- 同一 ARM64 `libvirglrenderer.so` 同时包含 Venus 和 Neptune。Venus 使用线程 render-server、THREAD_SYNC、ASYNC_FENCE_CB，Vulkan 动态加载统一走 `libwindowsvulkan.so` / Turnip。
- 不公布尚未实现的 CREATE_GUEST_HANDLE，不设置 USE_GUEST_VRAM；走标准 HOST3D/MAPPABLE backing 路线。没有要求手机提供 `/dev/udmabuf`。
- Venus 的 PCI subsystem 使用 `1100:1af4`，与所核对驱动模板的硬件 ID 对齐；Neptune 保留原值。
- Venus config 扩展提供 `DVMVRAM1` 和 **512 MiB** HOST3D 预算，避免对方 KMD 在缺描述时默认报告 16 GiB。共享 BAR 窗口仍是 8 GiB 地址空间，不会预分配这些显存。
- GPU ring fence 保留真实异步完成。没有 INFO_RING_IDX 的带 context 请求使用 context ring 0；同步控制命令及上下文销毁按各自完成语义处理。
- 销毁 context 后，未完成的同 context 请求以错误取消，避免 renderer 不再回调时永久阻塞后续队列。Android Venus SHM 严格检查 memfd sealing；Neptune ashmem 保留原有尺寸检查，不混用两种契约。
- 协议纳入快照媒体身份，拒绝跨协议恢复暂停状态。
- Venus 模式的“安装驱动”不会再引导安装旧 Neptune GPU 包。
- 性能采样会显示 VirGL2 是否公布，以及 VirGL2 和 Venus 是否分别创建过上下文。EGL 初始化失败时会保留 Venus，采样会显示 VirGL2 未启用。

## 使用与驱动边界

现有安装默认保留 UTM / Neptune，避免升级 APK 后让已安装的 Windows GPU 驱动失配。新模式在首页 GPU 协议中选择 **DroidVM / Venus**。

**切换宿主协议不等于完成 Windows 驱动迁移。** Windows 中仍需成套、同架构的 DroidVM KMD、UMD 和 Venus Vulkan ICD。原来的 UTM Neptune UMD 不能发送 Venus 命令。此 APK 没有悄悄替换客体驱动，也没有把 x64 INF 模板改名当 ARM64 驱动交付。

HOST3D/MAPPABLE 路线在 renderer 中有实现，但目标手机上的 Turnip 外部内存导出、映射以及客体 ICD 是否支持这条回退路径仍需实测。真实画面是否正确还取决于 Windows 共享纹理、GPU 完成同步、scanout 的格式/stride/offset 和布局，不能由编译通过推断。

## 验证

- `tests/test_gpu_backend.c`：使用受控动态库验证 Neptune/Venus 初始化 flags、capset 校验、失败清理和非法模式拒绝。它不验证 GPU 绘制。
- `tests/test_virtio_gpu.c`：104 项 GPU 协议检查通过，覆盖握手、capset、PCI/config 预算、context 与 fence；`scripts/test_host_io.sh` 总计 0 失败。该 runner 不模拟 BAR 的 MMU 快速映射，误触此路径会 abort，不能将结果当成 MMU 映射验证。
- `tests/RuntimeSettingsTest.java`：协议取值与现有运行参数校验。
- `tests/test_android_venus.c` / `android_venus_probe`：无需启动或修改 Windows 磁盘，验证两种真实上下文、Venus blob-0 映射、VirGL2 命令提交和各自的 ring-0 fence。D3D 绘制需在 Windows 内另测。
- APK 构建日志：`build/android/droidvm-gpu/apk-build.log`；renderer 构建日志：`.cache/android/gpu-build/virglrenderer-dual-build-console.log`。

本轮没有已连接的在线 ADB 设备，因此未取得手机上的真实 Venus probe、Windows 桌面或 D3D 绘制通过证据。

公开发布入口也未找到可核验的 Windows ARM64 成套 GPU 包：[KMD Releases](https://github.com/Droid-VM/virtio-drivers-windows-rs/releases)、[UMD Releases](https://github.com/Droid-VM/virtio-d3d11/releases)。DroidVM-Prebuilts 是 Android 宿主运行时；Mesa 的 ARM64 `.deb` 是 Linux 客体包，均不能作为 Windows 驱动安装。需要后续独立构建或取得可关联源码与哈希的完整 Windows 包。

对应的初始源码核对见 [DroidVM GPU 兼容性报告](/G:/GitHub/WindowsiOS/docs/droidvm-gpu-compatibility.md)。那份报告记录改造前的后端，不应再将其中“只公布 Neptune 7”等描述当作本轮之后的状态。
