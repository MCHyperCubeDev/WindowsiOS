# Android GPU 效率排查：2026-11-26

## 当前判断

已有 Neptune 实机记录显示，窗口输出已经走 Vulkan 拷贝和 EGL 导入。
有持续出画的一段采样中，四个 vCPU 几乎占满，约占进程 CPU 时间的
91%。下一步应优先确认来宾图形线程、命令准备和等待产生的 CPU 工作，
同时测量 GPU 实际忙碌时间，不能仅凭低 FPS 判断 GPU 算力不足。

上一轮只分析已有采样和当前源码，ADB 5038、默认 5037 均未发现设备。
随后经局域网 Agent 取得了新的实机数据，见
`docs/android-gpu-performance-live-20261126.md`。未安装 APK，
未改驱动、显示拓扑或产品代码。

## 可复核的采样

来源位于 `build/android/display-debug/`：

| 指标 | `vm-display-7610e66a36a3407b8e58d54e48ca6769` | `vm-display-84008d75efe64c4b9bb02dd44526e4ac` |
| --- | --- | --- |
| performance.csv 时间跨度 | 16.001 秒 | 4.997 秒 |
| 实际协议 | Neptune，capset 7 | Neptune，capset 7 |
| 成功呈现增量 | 545 帧，34.06 FPS | 0 |
| scanout 更新增量 | 546 | 0 |
| 进程 CPU，100% 表示一核 | 428.18% | 537.80% |
| vCPU CPU 总和 | 391.35%，四核各约 98% | 506.73%，六核各约 81–87% |
| trace 中 SUBMIT_3D 次数 | 5407 | 400 |
| SUBMIT_3D 宿主接口平均耗时 | 33.49 微秒 | 150.48 微秒 |
| fence_begin 到 fence_end 平均间隔 | 1.367 ms | 1.482 ms |
| 呈现准备平均耗时 | 1.461 ms | 没有呈现事件 |
| swap 平均耗时 | 0.931 ms | 没有呈现事件 |
| 显示锁等待平均耗时 | 0.32 微秒 | 没有呈现事件 |
| 呈现路径 | 全部为 path 4，egl-ahardwarebuffer | 没有呈现事件 |
| GPU 3D scanout 回读增量 | 0 | 0 |

CPU 百分比由累计 CPU 时间差除以采样时间计算。四个 vCPU 的 CPU
时间总和除以进程 CPU 时间约为 91.4%。宿主 CPU 时间不等于来宾
Windows 性能计数器中的 CPU 百分比。

两段采样的工作负载、vCPU 数量和显示状态不同，不能用来计算优化收益。
第二段没有新 scanout/flush，其零帧率不能作为渲染性能基准。
trace 与 performance.csv 的采集边界略有不同。

## 当前代码的分工

- Neptune 的宿主 D3D 绘制经原生 DXVK/Vulkan 执行；命令解码、
  资源查找和来宾驱动调用仍涉及 CPU。
- `android/native/gpu_buffer.c` 的 `hv_gpu_buffer_copy()` 调用
  `vkCmdCopyBufferToImage`，将 scanout 拷贝到 AHardwareBuffer。
- `android/native/gpu_present.c` 导入 AHardwareBuffer，以着色器处理
  通道转换并绘制到 Android Surface。上述有画面采样已走这条路径。
- 同一缓冲区复用前调用 `glFinish()`，拷贝提交后调用
  `vkWaitForFences(..., UINT64_MAX)`。当前只有一个桥接图像和 fence，
  存在串行等待，值得测量异步、多缓冲方案的收益。
- 阻塞等待的墙钟时间不能直接算作 CPU 计算时间；减少等待也不自动
  等于降低同样比例的 CPU 占用。
- `devices/virtio_gpu.c` 的 `readback_3d_scanout()` 会回读并复制像素，
  但上述两段记录该计数均无增长，不是它们的已知开销来源。
- `core/mmu.c` 已允许 GPU host-visible window 走软件 TLB 的直接
  内存访问路径，不能假定所有显存访问都逐条陷入 MMIO。

## 现有计时不能回答什么

`handle_submit()` 计时仅包围 `backend.submit_cmd()`。当前 renderer
proxy 的 `proxy_context_submit_cmd()` 会发送命令后返回；实际 Neptune
ring 解码、DXVK 工作和 GPU 执行不由这个计时完整覆盖。
因此几十微秒的提交接口耗时不能证明 GPU 绘制只花几十微秒。

VirtIO fence 也包含不同 timeline，不能把 trace 中的 fence 间隔直接
当作 GPU 渲染时间，或将全部 fence 间隔相加当作独占 CPU 耗时。

现有记录未包含 GPU busy、GPU timestamp、带符号的线程栈，
也没有同一负载下的 native 与 guest 对照，尚不能确定来宾 CPU
工作中有多少属于 DWM、软件渲染、驱动准备命令或轮询等待。

## 下一步测量与优化顺序

1. 固定一个持续绘制的来宾 D3D11 工作负载，确认实际 adapter、
   hardware/WARP 选择及窗口所属输出，保持分辨率和 vCPU 数量一致。
2. 同时采样 vCPU、Neptune ring 和 DXVK 线程栈，以及 GPU busy 或
   timestamp。缓存 renderer 已有 `NPT_DEBUG(PROFILE)` 的逐命令
   dispatch/等待统计，可优先使用，但须确认手机加载的库包含该实现。
3. 若确认有软件绘制、重复上传、回读或 CPU 图像转换，优先改成 GPU
   操作或复用共享资源；当前 AHardwareBuffer 出画路径已经避免 CPU
   像素转换，不应重复实现。
4. 单独计时 `glFinish`、生产者等待、Vulkan 拷贝、fence 等待与 swap，
   再判断多缓冲和跨 API fence 能否减少串行停顿。不得直接删除同步。
5. 若主要开销位于来宾驱动准备命令、JIT、资源管理或等待循环，应减少
   命令次数、重复映射和忙等；这些工作不能直接交给 GPU 着色器执行。

这些步骤是排查顺序，并非已实现的性能修复或已测得的提速比例。
