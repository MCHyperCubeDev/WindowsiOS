# Android GPU 专用线程

参考 AppleVM 提交 `8c97f27734e8ec0adc05dc066254dbb088a03cde` 的
`devices/virtio_gpu3d.c`，在现有 Android VirtIO GPU 实现中接入单个
`virtio-gpu` 工作线程。Neptune 和 Venus/VirGL2 使用同一套线程调度。

## 执行与同步

- 渲染器初始化、命令、Fence 轮询、复位和清理在同一个线程执行。
  EGL 上下文留在该线程，处理命令后不再释放给其他 vCPU。
- vCPU 通知只登记待处理队列并唤醒线程。线程短暂取得设备锁读取描述符，
  随后释放设备锁，再执行渲染器调用。每批每队列最多处理 64 条命令。
- 回包和中断短暂取得设备锁。设备复位递增运行代次，旧代次回包丢弃，
  防止旧描述符写入重新初始化的队列。
- 有未完成 Fence 时约每毫秒轮询一次；空闲时等待条件变量。
  Fence 创建失败返回错误，不伪装成 GPU 执行成功。
- GPU 资源由资源锁保护；MMIO 访问映射表使用独立的短期锁。
  调试截图和资源枚举使用 trylock，资源忙时跳过候选图像或枚举。
- 显存窗口表使用序列号发布，读者获取一致的窗口副本。
  撤销映射后，非 vCPU 线程也等待活动 vCPU 确认 TLB 失效，再释放内存。
  等待期间不持有设备锁。普通 RAM 指针查询不经过窗口表。

## 生命周期

暂停时先停下 vCPU，短暂排空 GPU 队列，再等待 GPU 线程进入空闲状态。
保存和恢复现场时 GPU 线程保持暂停，恢复显示的操作投递给该线程执行。
继续运行时保留的队列通知会重新处理。

虚拟机暖重启先暂停 GPU 线程，再复位设备和 CPU。GPU 线程处理完旧代次
资源后才消费新队列。退出时唤醒并 join GPU 线程，在该线程清理渲染器，
然后关闭其余宿主资源。

新增字段不写入持久现场文件。现有保存格式仍通过引擎构建 ID 检查兼容性，
升级前应在 Windows 内正常关机。

## 观测与验证

采样对话框与内部调试报告提供：

- GPU 专用线程是否启用、是否正在处理任务；
- 已处理命令数、渲染器轮询数、复位次数；
- 被丢弃的过期回包次数。

`scripts/test_host_io.sh` 中的 GPU 测试覆盖阻塞提交不持有设备锁、处理中
复位、过期回包、异步 Fence、Fence 创建失败、暂停后的通知保留，以及
渲染器调用的线程一致性和暂停状态下退出。

这些协议测试及 APK 构建不能证明 Windows 3D 图形正确或帧率提高。
实机仍需检查开机画面、桌面操作、暂停恢复、重启、关机及对应采样报告。

2026-11-25 的宿主崩溃定位到 `virgl_fence_set_fd`：同进程 render server
与公开 renderer API 重复初始化全局 fence 表，最后一个 Venus worker
退出时销毁了宿主仍在使用的 mutex。补丁
`patches/virgl-fence-shared-lifetime.patch` 为表增加共享引用计数，
锁保留到库卸载；最后一个持有者退出才清理表与已完成 fence 的 fd。
构建脚本自动应用此补丁。

`scripts/test_android_virgl_fence.ps1 -Serial <ADB_SERIAL>` 在 Android
上运行真实 `virgl_fence.c`，覆盖宿主持有期间 worker 退出、并发初始化
与清理、最终清理后访问和重新初始化。修复前可复现相同的
`FORTIFY: pthread_mutex_lock called on a destroyed mutex`，修复后通过。
