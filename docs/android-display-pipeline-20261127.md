# 2026-11-27 显示流水优化

本轮保留三个 AHB 缓冲槽、零超时的 GLES fence 检查和 Vulkan 源拷贝完成等待。
不改变客体驱动，也没有把 GPU 忙改成 CPU 像素拷贝。

## 已实现

- AHB 拷贝完成后立即释放 framebuffer 锁，再导入 EGLImage、采样、绘制。
  此后使用槽位持有的 AHB 和预先捕获的 FourCC / generation。
  GLES 上传路径在客户端像素上传及 DMA 同步结束后释放源锁。
  直接 DMA-BUF 路径仍保持原有源保护，不能将它当作独立 AHB 提前释放。
- 提前释放后若 EGL 绘制失败，不再进入读取旧源指针的 CPU 回退。
  下一次绘制重新取当前源；释放之前的失败保留原有处理。
- VirtIO 输出无更新时，渲染线程等待新帧事件，最长 50 ms；flush、
  新 scanout、清屏、Surface 和手动切屏均可唤醒。用事件序号处理
  “检查后、入睡前”到达的新帧，使用 CLOCK_MONOTONIC 避免宿主校时影响。
  事件未初始化成功时退回原有帧节奏，不无限等待。
- RAMFB 的 CPU 直接写像素没有逐帧事件，继续按原节奏检查。
  GLES / Vulkan 槽位忙也按原节奏重试，不误判为静止。
- 从事件等待返回后重置节奏基准，避免沿用入睡前的过期 deadline；
  活跃绘制仍保留原有节奏，不在已阻塞的 swap 后额外强加一帧延时。

## 新统计

每秒性能采样增加：

- `display_lock_wait_ticks`、`display_lock_hold_ticks`、`display_lock_hold_max_ticks`
- `display_copy_ticks`、`display_copy_wait_ticks`、`display_copy_wait_max_ticks`
- `display_slot_busy`、`display_producer_busy`
- `display_waits`、`display_event_wakes`、`display_wait_timeouts`、`display_wait_ticks`

ticks 使用引擎的 24 MHz 时基。`display_copy_ticks` 是提交到拷贝完成的宿主墙钟耗时，
`display_copy_wait_ticks` 是 fence 调用的墙钟耗时，不等于独立 GPU 执行时间。
最长值从进程开始累计；比较同负载区间时对累计值取差，峰值不能直接相减。

GPU 跟踪增加 `present_stages`：
generation、update、持源锁微秒、拷贝提交及完成微秒、fence 等待微秒、busy 原因。
busy=1 表示 GLES 槽位忙，busy=2 表示源生产者或 Vulkan 槽位忙。
`present` 原有字段含义保持不变。

## 验证

- `scripts/test_display_present.sh`：真实 EGL / GLES 像素读回、屏幕切换、
  三槽轮换、忙跳过、回退与清理；模拟 AHB 导入边界。
  释放源回调立即清空源几何/格式/指针，以检查后续绘制不再读取被替换的源。
- `scripts/test_host_io.sh`：协议、DMA、framebuffer 与显示来源回归；
  新增并发 flush 唤醒、入睡前事件不丢失、新 scanout / 清屏唤醒和空闲超时。
- `scripts/build_android.ps1`：当前全部原生源码、Java、资源重新构建，
  Java 功能断言、签名与 16 KiB 对齐通过。

尚未做手机上的同负载帧时间、温控、功耗或输入延迟对比。
本轮不声称已经实现 GPU 全异步拷贝或 Windows 视频硬解。

后续优先根据 copy / lock / busy 统计选择下一步。源缓冲仍可能由客体 CPU 修改，
不能只删除 `vkWaitForFences`；必须先有生产者也遵守的复用与同步协议。
