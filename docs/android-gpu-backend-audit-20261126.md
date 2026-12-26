# 2026-11-26 GPU 后端索引与修复

2026-11-27 更新：三槽缓冲已由后续修改落地，本轮继续缩短 framebuffer 持锁范围、
增加新帧事件调度和阶段统计，见 `android-display-pipeline-20261127.md`。
下表描述的是当时的不足，不能将其中“单缓冲、每帧 glFinish”当作当前状态。
视频解码另见 `android-video-decode.md`。

CodeGraph 已同步，索引 441 个文件、10,218 个节点和 27,927 条关系。
本轮沿 `virtio_gpu`、renderer proxy、共享显存、fence 和 Android 呈现
代码检查；未修改来宾驱动或暂停中的屏幕切换 UI。

## 已修复：GPU 显存快速映射容量只有 16 个

原实现的 `HV_MAX_WINDOWS=16` 限制了软件 TLB 可直接访问的宿主窗口。
`devices/virtio_gpu.c::add_map()` 忽略
`hv_machine_map_window()` 的失败返回，仍设置 `mapped=1` 并成功回包。
超出的资源随后只能经 `shm_read/shm_write` 加锁、遍历资源链表，
逐个小访问复制数据。

已有现场并非只有少量资源：

- `vm-display-7610e66a36a3407b8e58d54e48ca6769`：19 个 `mapped=1`。
- `vm-display-84008d75efe64c4b9bb02dd44526e4ac`：列出的资源中有 42 个。
- `vm-display-efef04f9c7fe419dbb7de929746f5ec5`：列出的资源中有 74 个。

这些字段来自旧现场，证明资源数量超过原快速窗口容量。
尚未在手机安装本轮修复，因此不能据此报告提速比例。

现在：

- `core/window.c` 使用按需增加的 64 项存储块，没有原来的 16 项上限。
  存储块只在机器清理时释放，读者仍通过序列号取得一致的窗口副本。
- GPU 仅在真实快速窗口安装成功后才发布映射记录并成功回包。
  失败回滚 renderer 映射并返回错误，不再伪装成功。
- GPU 映射要求地址和大小覆盖完整的 TLB 页面。无法支持的映射明确
  失败，不把未覆盖的边缘留给 MMIO 搬运。
- GPU 共享 BAR 的 MMIO 回调不再复制资源数据。合法访问通过
  真实窗口和软件 TLB 直达映射内存；非法访问返回空洞值或忽略写入。
- 撤销映射仍等待相关 vCPU 确认 TLB 失效，防止访问已释放资源。
- 调试报告增加 `fast_windows`，性能采样增加 `gpu_fast_windows`，
  便于安装后核对实际快速映射数量。

## 仍存在的后端不足

| 优先级 | 代码位置 | 具体不足与改进方向 |
| --- | --- | --- |
| 高 | `android/native/gpu_present.c::hv_android_gpu_draw`、`gpu_buffer.c::hv_gpu_buffer_copy` | AHB 桥接只有一个图像、命令缓冲和 fence。复用前 `glFinish()`，提交拷贝后同步等待 Vulkan fence，缺少多帧流水。可改为多缓冲和明确的跨 API 同步。 |
| 高 | `android/native/android_vm.c::Java_org_windowsios_android_VmNative_draw` | 进入 GPU draw 时仍持有 framebuffer 锁，而 draw 内包含上述等待。GPU worker 发布 flush 也需要该锁，显示等待可以反过来阻塞后续设备命令。需要可保留资源寿命的帧快照，再缩短持锁时间。 |
| 中 | `core/window.c::window_barrier` | 每次增删映射都请求各核清空 TLB 并同步。资源创建频繁时会放大 CPU 间同步开销；需评估新增映射及撤销映射能否采用更细粒度策略，不能直接删除撤销屏障。 |
| 中 | `devices/virtio_gpu.c::gpu_worker`、`fence_done`、`poll_renderer` | 未完成 fence 依靠约 1 ms 定时轮询，pending 和资源记录均为链表。可接入 renderer 的完成事件并优化查找，降低唤醒和扫描开销。尚未测得它们占当前总 CPU 的比例。 |
| 路径相关 | `devices/virtio_gpu.c::readback_3d_scanout` | 普通 3D scanout 回读完整资源，再做 CPU memcpy；没有使用 flush 矩形限制回读范围。具备条件时应导出 GPU 资源直接呈现。当前 Neptune blob 现场回读增量为零，不能把这条路径算成当前主因。 |
| 路径相关 | `gpu_buffer.c`、`gpu_present.c` | 桥接失败后会保留失败状态并进入已有纹理上传路径，需等 Surface 重建才重新初始化。这是另外一条像素呈现回退路径，本轮共享显存修复未修改它。 |
| 观测 | `devices/virtio_gpu.c::handle_submit` | 提交计时只包围 proxy 提交接口，不包含完整的 ring 解码、DXVK 执行和 GPU 时间。应补实际 GPU timestamp/busy 与每阶段计时。 |

## 还有哪些工作能交给 GPU

更有价值的方向是避免 CPU 回读、使用 GPU 资源直接呈现、GPU 拷贝、
颜色转换及合成，并让生产者与显示消费者异步重叠。
Neptune 当前 blob 呈现本来就已有 Vulkan 拷贝和 GLES 着色器处理，
不应把它误认为纯 CPU 图形实现。

命令解码、对象查找、队列管理和来宾 CPU 执行需要优化其自身开销；
没有现成的 GPU API 能把这些工作整体转交给着色器。

## 验证与产物

- 宿主协议测试通过：257 个真实映射的扩展、并发查找、跨块删除和
  重用；70 个 GPU blob 均核对实际快速窗口；失败回滚和重试；
  MMIO 回调不再复制映射数据。
- ARM64 Linux/QEMU 执行真实 MMU 测试，5794 项检查零失败，其中包含
  193 个窗口全部成功补入 TLB；计数器和宿主特征函数使用测试 shim。
  这不是手机实测。
- Android ARM64 `windowsandroid`、`android_mmu_test` 和
  `android_core_test` 构建通过。
- `build/android/windows-arm64-gpu-fastmap-debug.apk` 以此前已构建的
  multiscreen APK 为底包，仅替换 `libwindowsandroid.so` 后重新签名。
  DEX、资源及其余 ZIP 文件内容保持一致，未编译暂停中的 UI 改动。
- 引擎构建指纹变化，旧的暂停现场不能跨版本恢复。
  应先在 Windows 内正常关机，再安装新 APK。

尚未安装此 APK，也没有本轮修改前后的同负载手机性能对照。
