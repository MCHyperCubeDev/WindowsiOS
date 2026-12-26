# Windows 视频硬解缺口：2026-11-27

## 当前源码证据

项目实际构建的 `.cache/android/downloads/dxvk-native/src/d3d11/d3d11_device.cpp`：

- `D3D11VideoDevice::GetVideoDecoderProfileCount()` 返回 0。
- `CreateVideoDecoder()`、`GetVideoDecoderProfile()`、
  `CheckVideoDecoderFormat()`、`CreateVideoDecoderOutputView()` 返回 E_NOTIMPL。
- `GetVideoDecoderConfigCount()` 返回成功，但配置数量为 0。

`d3d11_video.cpp` 的 GetDecoderBuffer、ReleaseDecoderBuffer、DecoderBeginFrame、
DecoderEndFrame、SubmitDecoderBuffers 同样未实现。已经实现的视频处理/颜色转换
不能替代视频码流解码。

`scripts/build_android_gpu.ps1` 给 virglrenderer 传入 `-Dvideo=false`；
现有 VirGL 视频代码面向 VA-API，不能只把选项改为 true 就得到 Android MediaCodec。
当前自研 Android native 后端没有 AMediaCodec / MediaCodec 解码桥。

Neptune 协议生成代码已有 ID3D11VideoDevice / VideoContext / Decoder 等接口定义，
但通用生成代码并非完整可用的视频传输。需要另外核对压缩 buffer 的获取、
写入和回收是否真正跨客体/宿主实现。缓存中的 Triton UMD 没有已完成的视频 DDI，
未处理的 caps 默认清零；不能据此假装公布可用 decoder profile。

以上是本地源代码证据，不是手机当前加载 DLL / 实际播放器所选解码器的证明。
1080p 严重卡顿符合客体软件解码压力增大的表现，但仍要排除网络、视频编码类型、
丢帧和呈现阻塞。

## 已准备的只读客体探针

构建：`scripts/build_guest_video_probe.ps1`

产物：`build/android/guest-video/video-capabilities-arm64.exe`

在 Windows ARM64 客体执行并保存 stdout。逐个硬件 DXGI adapter 创建 D3D11 device，
查询 ID3D11VideoDevice、枚举 profile，并查询 NV12 / P010 的 1920x1080 decoder
配置。保留原始 HRESULT，不以 WARP 成功冒充硬件支持。
输出为 JSON 行，`actual_decode_tested=false`。
配置可枚举也不证明真实码流已正确解码，仍需解码与像素验收。

## 加入透明硬解所需的完整工作

目标链路为 Windows 播放器 → 视频 DDI / 解码接口 → Neptune → Android MediaCodec
→ 可由现有 3D 链路消费的 GPU 图像；不以宿主独立播放器替代 Windows 内视频。

1. 确认目标播放器和实际编码：H.264 / HEVC / VP9 / AV1、8/10 bit、帧率。
   Edge 可看 `edge://media-internals` 中 codec、decoder 名称及掉帧情况。
2. 实现并接通压缩码流、参数集、参考帧、时间戳和 seek/flush 的传输。
   D3D11/DXVA 输入不是任意完整 MP4 文件，不能简单把结构体原样交给 MediaCodec。
3. 建立硬件 codec 会话、处理分辨率变化和延迟输出，正确映射输出帧到客体目标。
   优先 GPU 可共享图像及 NV12/P010 颜色转换，避免整帧 RGBA 回读。
4. 仅对实际可创建且通过解码测试的 codec/profile/尺寸向客体公布支持。
5. 验收包括连续 1080p 视频出图、seek、暂停/恢复、音画同步、
   多会话清理和同场景 CPU / 掉帧对照。

当前仅完成缺口定位及探针，完整 Windows → MediaCodec 硬解尚未实现。
