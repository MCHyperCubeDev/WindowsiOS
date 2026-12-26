# GPU 三缓冲与 CPU 计时优化

本轮只修改源码、执行宿主回归测试和编译 Android 原生库/测试程序；没有打包或安装 APK，没有实机提速数据。

## GPU 呈现

`android/native/gpu_buffer.c` 将原单张 AHardwareBuffer 改为三个独立槽位。每槽拥有 Vulkan image、memory、command pool、command buffer、fence 和源 DMA-BUF 导入记录。按需分配，尺寸或格式变化时仅重建已退役槽位。

`android/native/gpu_present.c` 为每槽缓存独立 EGLImage、GLES texture 和 GLsync。正常帧不再调用 `glFinish()`：绘制后插入 GLES fence 并 flush，下一次以零超时检查完成状态，只复用完成的槽位。三个槽位全忙时跳过本次 draw，保持最近已呈现画面，不进行 CPU 上传。源 DMA-BUF 尚未 ready 时也跳过，下一次重试。桥接不可用仍进入已有 GLES 上传回退。

Surface 清理时才统一等待 GLES，删除三槽图像、纹理和同步对象，释放 AHB 引用，再释放 Vulkan 桥接资源。源 Buffer 使用 EXTERNAL acquire/release barrier，目的 AHB 使用 FOREIGN acquire/release barrier。

### 同步边界

本轮保留 Vulkan copy 完成后才返回的 fence 等待。源画面可能由来宾 CPU mmap 写入，CPU 写入不会自动遵循导出的 DMA-BUF 读 fence；立即异步返回会让源在 GPU 读取期间被改写。调用方仍在 framebuffer 锁内等待本次 copy 完成，GLES 对前几帧的采样通过三个目的槽位重叠执行。

因此本轮是三缓冲消费者流水，不是完全异步的源提交队列。framebuffer 锁缩短、源资源保活/释放协议和彻底消除 Vulkan CPU wait 留待后续独立实现。不要直接删除该等待。

三缓冲会增加两张全尺寸目的图像的内存。1440×2532、4 字节像素时，比单缓冲约多 27.8 MiB，实际取决于 AHB 行对齐和驱动分配。

## CPU 计时

普通系统寄存器读取不再无条件获取当前时钟，仅 counter、TVAL、CTL、PMCCNTR 分支取时间。

Android 内联 counter 先将 19.2/24 MHz 宿主值归一化，再动态读取并减去机器 counter_bias，之后应用 CNTV offset 或 PMCCNTR 128 倍换算。机器结构中较大的字段偏移按可编码立即数分段寻址。恢复时保留宿主计数器能力，停止所有 vCPU 后更新 bias，已编译块通过读取当前 bias 适应多次恢复，无需仅为关闭计数器内联而全清 JIT。

helper 逐次统计方式、JIT 回收策略及访存分组回退本轮保持原实现。

## 已执行验证

- 宿主真实 EGL/GLES 回归：60 次显示源切换、CPU 写 RAMFB、Surface 重建和像素读回通过。
- 三缓冲回归：0→1→2→0 轮转、槽位复用不重导入、确定性全忙跳过、producer 忙跳过、上传回退与引用清理通过。此项替换 AHB/EGLImage 导入和源同步边界，shader/texture 渲染仍真实执行；未覆盖手机 Vulkan/AHB 驱动。
- CPU 结构检查 4 项通过；扩展 Android 原生 counter 测试覆盖 EL0/EL1、频率路径、两次 bias 更新和既有块复用，已编译但尚未在设备执行。
- 工程 NDK r30/API28 原生库和 android_core_test 构建通过，不涉及 Gradle/APK 打包。

运行宿主检查：

```sh
sh scripts/test_display_present.sh
python3 tests/test_android_counter_structure.py
```

后续设备验证应覆盖实际 AHB/Vulkan 呈现、持续窗口绘制、尺寸/输出切换、Surface 销毁重建、暂停与重复恢复，并比较相同负载下 CPU 时间、呈现间隔和内存。当前结果不用于宣称 FPS 或 CPU 收益。
