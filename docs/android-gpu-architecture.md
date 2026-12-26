# Android DX11 与 UTM 实现对照

## Android 显示链路

固件使用 RAMFB GOP，Windows 驱动准备好后通过 VirtIO 接管同一个
scanout 0。3D 用 UTM virglrenderer 的 Neptune 后端和 Android 原生
DXVK。`SET_SCANOUT_BLOB` 绑定缓冲区，`RESOURCE_FLUSH` 允许出画，
显示端优先使用渲染器导出的实际像素格式。VirtIO 释放 scanout 后，
显示端重新使用 RAMFB 保存的配置。

UTM 的 macOS 端用 Metal 呈现。Android 在 EGL 支持时直接导入 DMA-BUF。
骁龙 8 Gen 3 测试机的系统 EGL 没有 `EGL_EXT_image_dma_buf_import`。
这类设备用 Turnip 把线性 VirtIO scanout 拷贝到 `AHardwareBuffer`，
然后以 `EGL_NATIVE_BUFFER_ANDROID` 导入。调试报告将该路径标为
`egl-ahardwarebuffer`。两种 GPU 导入方式均不可用时仍可上传像素或
由 CPU 拷贝。桥接在 Vulkan 写完后才让 EGL 读取，并等待 EGL 读完才
复用原生缓冲区；源缓冲区仍依赖 VirtIO flush 与 DMA-BUF 的生产者同步。
Android 仅在 VirtIO 发布新画面时上传并提交，复用同一缓冲区的后续
`RESOURCE_FLUSH` 也会提交。RAMFB 没有更新通知，仍定时读屏。
等待 EGL 换帧或 CPU 提交时，不再持有客体 framebuffer 锁。

### 客体刷新率

Android 首页可选择客体首选刷新率 60 Hz 或 120 Hz（默认 120 Hz）。
正常关闭 Windows 后冷启动，VirtIO GPU 为当前分辨率上报两档 EDID 时序，
将选择的档位放在首位。像素时钟超出基础 EDID 容量时使用 DisplayID 扩展，
不再为此将首选 120 Hz 降档。Android Surface 的刷新请求与此设置独立。

UTM v0.6 的 Windows 驱动先读取首选时序，并用单一刷新率生成 VidPN 模式；
它还会整理暴露给 Windows 的 EDID。因此应从 App 切换首选档位，不依赖
Windows 同时列出两档。实际客体刷新率与应用产帧率仍须分别实测。

## 上游依据

- UTM 官方文章，2026-07-24：
  <https://blog.getutm.app/2026/introducing-triton-directx-11-driver-for-qemu/>
- Neptune 架构：
  <https://blog.getutm.app/2026/introducing-neptune-direct3d-virtualization-for-qemu/>
- Windows 内核驱动：
  <https://github.com/osy/kvm-guest-drivers-windows/tree/neptune>
- Windows 用户态驱动：
  <https://github.com/osy/virtio-win-mesa/tree/neptune>
- 宿主协议实现：
  <https://github.com/utmapp/virglrenderer/tree/macos-next>
- Linux 原生 DX11 后端：
  <https://github.com/osy/dxvk>

UTM 文章中的 macOS 运行示例使用 HVF。它能说明图形链路，不能直接作为
Android JIT 模式已支持 Windows 3D 的实测证据。

## CPU 与 GPU 的分工

JIT 翻译虚拟 CPU 指令。3D 加速另走虚拟显卡协议，不要求将 Direct3D
绘图工作交给 JIT 逐条模拟。降低到 DX11 也仍然需要完整的显卡驱动和宿主后端。

UTM 的 Windows 路径：

1. 应用调用 Windows 自带的 Direct3D 11、DXGI。
2. Triton 用户态驱动实现 Windows DDI，并重建可转发的 Direct3D API 调用。
3. 内核驱动经 VirtIO GPU 队列传输 Neptune 命令、共享内存和同步信息。
4. 宿主 virglrenderer 的 Neptune 模块执行协议。
5. macOS 后端使用 DXMT / D3DMetal；Linux 后端使用原生 DXVK。

Android 的对应路径应为 Windows DDI → Triton/Neptune → VirtIO GPU →
Android 原生 DXVK → Vulkan → 手机 GPU。

## 当前工程中的实际状态

- `devices/virtio_gpu.c` 已实现 capset 7、context、blob、SUBMIT_3D、fence、
  host-visible BAR 以及 SET_SCANOUT_BLOB。
- `devices/virtio_gpu_backend.c` 已动态加载 virglrenderer 的 Neptune 接口。
- 原有 APK 打包了 virglrenderer、epoxy、vkd3d-proton D3D12 两个库。
- 原有 APK **没有** Neptune 默认加载的 `libd3d11.so` 和 `libdxgi.so`。
  上游 `npt_library.c` 分别加载这两个库；缺少 D3D11CreateDevice 时，
  `npt_overrides_toplevel.c` 返回失败。因此原有 DX12 宿主自检不能证明 DX11 可用。
- Android Surface 最后仍通过 CPU 转换、复制映射帧。这个呈现开销与是否由
  GPU 渲染是两回事，尚未完成零拷贝显示路径。

已经修复 VirtIO notify capability 与 shared-memory capability 重叠的问题，
但修复版 APK 的 Windows 启动测试仍未进入桌面。
现场 GPU status 为 0、队列未启用，不能单凭这份快照断定驱动从未运行；
驱动失败后重置设备也能留下相同状态。

2026-11-18 的额外内核采样定位到 `HalProcessorIdle + 0x18`，
不是已经证明的内核死锁或 bugcheck。

## 验收顺序

1. Android 宿主成功加载 DXGI 和 DX11 原生库，校验 directx-native ABI。
2. 宿主以 feature level 11_0 创建设备并完成 GPU 绘制、读回核对。
3. 启用 Windows VioGpu3D 后正常进入桌面。
4. Windows 内创建 D3D11 硬件设备并运行实际渲染程序。
5. 检查 WARP / 软件设备回退、显示更新与持续运行稳定性。

第 1、2 项通过只能证明宿主后端；第 3、4 项未通过前，不宣称虚拟机已支持 DX11。

## DXVK 与手机驱动的实测

2026-11-18，原厂 Adreno 750 Vulkan 1.3.128 驱动无法运行当前 UTM
原生 DXVK 2.7.1：缺少 KHR_load_store_op_none、maintenance5/6 和
pipeline library 等要求。没有通过删除 DXVK 功能校验来绕过。

新增进程内 Turnip 加载路径：DXVK、Neptune hostmem 和 D3D12 后端
统一加载 `libwindowsvulkan.so`，由 AdrenoTools 加载随 APK 打包的
Turnip，保留 Android 系统显卡驱动。APK 使用提取本地库的打包模式，
满足 AdrenoTools 的 hook 目录要求。

手机原生自检已验证：

- 实际枚举到 Turnip Adreno 750、Vulkan 1.4.335。
- DXVK native ABI 1，硬件 D3D11 feature level 11_0 创建设备成功。
- 线性共享纹理导出 dma-buf、描述布局校验及 OpenSharedResource 成功。
- GPU 清屏、staging 读回，以及 dma-buf CPU 映射读取的像素一致。

这里的共享纹理导入仅验证创建成功；尚未验证两个 D3D 设备间的
共享纹理读写和 fence 同步。GPU 清屏也不等于游戏着色器测试。
实测文件位于 `build/android/turnip-vulkan-probe.txt` 和
`build/android/dx11-shared-readback.txt`。

构建顺序：`scripts/build_android_turnip.ps1`，
然后对 `dxvk-native`、`virglrenderer`、`vkd3d-proton` 分别运行
`scripts/build_android_gpu.ps1 -Target ...`，最后运行
`scripts/build_android.ps1`。宿主测试通过后才验证 Windows 启动及来宾 DX11。

新版 APK 已安装。首次启动进入 Windows 恢复页，错误 `0xc0000001`；
重试并重新打开虚拟机后仍停在加载界面。完整日志未记录 GPU status 写入，
现场队列未启用、status 为 0。内核采样仍在 `HalProcessorIdle + 0x18`。
这说明此轮还未走到可观察的 VirtIO GPU 功能协商，不能把宿主测试通过
当作开机问题已修复。进一步等待线程分析尚未完成，无线调试连接随后中断。

## 启动复位等待的现场

2026-11-18 后续采样确认 `viogpu3d.sys` 已加载。`csrss.exe` 的线程 472
存在经过帧指针核验的调用链：`vdev_sleep` → `vio_modern_reset` →
`virtio_device_initialize`。运行中 sleep 和 reset 两段函数的字节与本地
签名驱动相同。状态寄存器虚拟地址映射到正确的 BAR4 + `0x14`，但 PCI
Command 为 `0x4`，未启用 Memory Space Enable。现场保存在
`build/android/dx11-waits-20261118-2012/reset-check.json`。

此时 BAR 访问被 PCI 层拒绝：复位写入丢弃，状态读回全 1，而驱动的复位
循环没有超时。宿主内部 status 为 0 不能证明来宾能读到 0。临时调试将
Command 改为 `0x6`，后续后台代理恢复心跳；尚不能由心跳证明桌面或硬件
渲染正常，来宾状态查询超时，截图与后续诊断仍待确认。

设备原先声明为 VGA 类 `0x030000`，却未实现 VGA 兼容接口。已改为与缓存
UTM/QEMU `virtio-gpu-pci` 相同的 Display Other 类 `0x038000`，并添加实际
GPU 实例的分类回归检查及 PCI Command 变化日志。修正版 APK 已构建并通过
签名校验；无线 ADB 再次中断，尚未安装或完成手机回归。此修正尚不能证明
是谁清掉了 Memory Space Enable，仍需从启动日志验证该位的变化。

## 2026-11-19 新驱动启动转储与分页段候选修正

手机上的后续版本已经走过设备复位。来宾绑定了 2026-11-17 的签名
`viogpu3d` v0.6（`oem3.inf`），但正常启动仍蓝屏。安全模式导出的
`build/android/guest-crash-reports/111926-12031-01.dmp` 确认：

- `0x1000007E / C0000005`，系统启动约 11.5 秒。
- `dxgmms2!VIDMM_GLOBAL::InitPagingProcessVaSpace+0x604`，
  `ldr x20,[x19,#0x80]`，`x19=0`，读取地址 `0x80`。
- 驱动模块时间戳为 2026-11-17，故障点与旧驱动的现场采样相同。

已缩小到分页 DMA 缓冲区的分配对象：`InitPagingProcessVaSpace` 从
DMA 缓冲区 `+0x40` 读取该对象，之后直接解引用；同版本的
`VIDMM_DMA_POOL::AddDmaBufferToPool` 在分页段掩码非零时调用
`CreateOneAllocation` / `OpenOneAllocation` 建立该对象，掩码为零时则
走系统内存分配路径。签名驱动的 `PagingBufferSegmentId=0`。
这条路径与空指针吻合，但小转储没有保留对象所在的堆页，仍需启动验证
才能排除其他影响。

候选补丁保存在 `patches/viogpu-wddm-paging-segment.patch`，针对上游
`d25bb08`，只修改 `viogpu3d/viogpu_adapter.cpp`：

- 两种段查询共用的 `FillPagingBufferInfo` 改用段 2，即现有的 CPU
  可见 host shmem；段 1 仍是 CPU 不可见 aperture。
- 没有段 2 时返回 `STATUS_NOT_SUPPORTED`，避免成功报告不存在的段。
- 保持缓冲区大小、私有数据 ABI、显存段大小和用户态驱动不变。

这还是候选修正。构建或辅助函数检查不能证明客户机能够正常启动。
修改的 SYS 不再具有上游包的微软签名，不能与原 CAT 混装或直接覆盖
DriverStore。应保留安全模式恢复入口，单独准备测试包和恢复方案后，
再验证正常启动、来宾硬件 D3D11 和桌面稳定性。

## 2026-11-19 客户端配套复核与候选暂停

安全模式代理查询与文件哈希复核确认，来宾绑定的 SYS、INF、CAT 和用户态
DLL 均对应原始签名 v0.6 包；手机已安装 APK 中的 ARM64 库也与当时构建
产物相同，没有发现驱动与用户态 DLL 混装。审计记录：
`build/android/gpu-client-binary-audit.json`。

**暂停安装上述 Paging2 候选包。** 继续追踪发现，宿主段 2 的 256 MiB
共享内存 BAR 仅在 blob 映射覆盖的区域具有实际后备内存。VidMm 自己建立
的分页 DMA 分配未必有驱动的 KMD allocation，而当前驱动对
`hAllocation == NULL` 的部分分页操作直接报告成功，没有建立相应 blob
映射。仅把 `PagingBufferSegmentId` 改为 2 尚未证明能够提供可用的分页
缓冲区，不能视为可安装修复。已暂存的测试包保留作诊断，未安装，未修改
来宾信任或启动策略。

客户端确实存在独立的协议缺陷，已在 Android 0.9 修复：

- 来宾资源 ID 单调递增，宿主原先将 ID 直接用作 256 项数组下标，
  从 ID 256 起就会拒绝；现按完整 32 位 ID 管理实际存活资源。
- 移除 64 个 BAR 映射槽的固定限制，校验映射重叠、范围与溢出，
  失败时撤销后端映射，并让 scanout 与 BAR 共用已建立的映射。
- GPU 复位释放映射、资源记录、2D shadow 与待完成 fence，避免后端
  已复位而客户端仍持有旧记录。

独立手机原生测试通过完整 virtqueue/BAR 路径验证这些行为，使用假 renderer，
不是 Windows D3D11 验收。实际 Windows 正常启动、DX11 和云母效果仍未通过。

显存仍是固定 256 MiB BAR 窗口，驱动另有 1 GiB aperture 地址区间；
后者不代表预分配了 1 GiB 物理显存，实际资源仍使用来宾及宿主共享内存。

同版 Android 生命周期改动包括：底部可横向滑动的 F1–F12，PSCI 重启时
同步磁盘/NVRAM 并重新进入固件，前台服务持有虚拟 CPU、DNS、部分唤醒锁
及用户要求的静音循环音轨。切换应用只暂停画面绘制；明确停止时先等待
native 返回并保存磁盘再结束进程。JIT 自适应范围改为 512–2048 MiB，
内存规划包含索引开销，分配重试也不低于 512 MiB；这表示缓存容量，
不保证启动时已有 512 MiB 翻译代码或常驻物理页。

## 2026-11-19 独立 RAM 分页段测试

新的候选补丁为 `patches/viogpu-wddm-backed-paging-segment.patch`，替代已暂停
的 Paging2 方案。驱动分配并清零 16 MiB 连续来宾内存，作为最后一个
CPU 可见、缓存一致的非 aperture 段；分页缓冲区使用该段。原有 aperture、
blob BAR 和用户态驱动保持原布局。无 allocation 的分页 Fill 对新段执行
实际写入，并检查地址、大小、对齐和溢出。

ARM64 编译、CAT 生成、测试签名，以及使用实际 WDK 结构的段描述/Fill
辅助函数检查通过；这些结果不代表 Windows 启动或 D3D11 验证通过。
测试包版本为 `100.6.101.58001`，位于
`build/android/gpu-backed-paging-test`。

来宾首次安装被 Code Integrity 拒绝；实际进入测试签名安全模式后，候选包
已安装并绑定为 `oem4.inf`，版本 `100.6.101.58001`。已备份原驱动和 BCD，
按用户要求将带测试签名、网络的安全模式设为默认第一项；正常模式使用
独立的一次性测试启动项，不改变此默认项。

候选包的正常启动已到达桌面，但显卡报 `CM_PROB_FAILED_POST_START`
（Code 43），服务停止，仍由 Microsoft Basic Render Driver 提供 D3D11。
随后通过 `pnputil /restart-device`，设备暂时变为 `CM_PROB_NONE` 且服务
运行，但默认 D3D11 仍使用微软软件渲染，因此不能视为 GPU 修复成功。
此时 DXGI 仍枚举不到 VirtIO。图形内核 ETW 随后明确记录：
`DMA buffer can only be allocated from an aperture segment.`，紧接着是
分页 DMA 池初始化失败和适配器启动失败。设备管理器暂时显示正常及服务
运行，都不能取代图形内核与 D3D11 验收。

验收程序 `tests/test_windows_guest_dx11.c` 已修正：该来宾的 Microsoft
Basic Render Driver 会报告 `Flags == 0`，仅检查软件标志或使用
`D3D_DRIVER_TYPE_HARDWARE` 都会误判。现在必须从 DXGI 找到
`1af4:1050` 并显式创建设备，再验证清屏及像素回读；此检查仍不代表
DWM 已切换到该适配器，也不代表云母效果或重启稳定性通过。

## 2026-11-19 aperture 分页修正

停止使用上述独立 RAM 段候选包。新补丁
`patches/viogpu-wddm-paging-aperture.patch` 基于原始 `d25bb08`，
将两种段查询共用的 `PagingBufferSegmentId` 从 0 改为已有 aperture
段 1；段数量、内存布局、DMA 私有数据及用户态驱动均使用上游实现。
`100.6.101.58003` 已完成 ARM64 构建、CAT 生成及同一测试证书签名，
客户机暂存的 13 个驱动文件及签名校验通过。随后已安装为 `oem5.inf`，
正常模式重启到达系统，设备错误码为 0，`VioGpu3D` 服务运行；DXGI
可以枚举到 `1af4:1050`。

显式选择该 VirtIO 适配器的 D3D11 验收仍失败，创建设备返回
`0x887a0004`。用户态驱动报告 `RES_INFO` 中的 blob 尚未创建，重试
101 次后无法创建 ring。分页初始化修正已通过这次正常启动验证，
但 GPU 3D、DWM 和连续重启稳定性尚未通过验收。

按用户最新要求，已将 `Windows GPU Normal Mode - Test Signing` 设为
默认第一启动项，测试签名开启且没有 `safeboot`；启动菜单等待 5 秒。
带网络、测试签名的安全模式保留为第二项。代理执行后已重新读取 BCD
核对默认 GUID、菜单顺序与两个入口的标志，并导出修改前的 BCD 备份。
这替代了前述“安全模式为默认、正常模式仅一次性启动”的配置。

## 2026-11-19 上游相似问题对照

以下为读取上游问题、PR 正文及评论后的对照，不能替代 Android 实测。
用户当前报告启动画面反复闪黑、图标错乱；21:43 的手机截图已显示桌面，
但单张截图不能验证闪黑停止。上次明确的 D3D11 实测仍是
`RES_INFO reports blob not created`、`failed to create ring`。

- UTM #7812（https://github.com/utmapp/UTM/issues/7812）：
  Linux Neptune + DXVK-native 的运行报告指出，配套 D3D11 库的依赖
  若误加载发行版 DXGI，会导致 DXGI factory 创建失败、每次
  `RESOURCE_CREATE_BLOB` 返回 `ERR_UNSPEC`，DWM 循环失败。
  报告通过修正库的 rpath 解决。Android 应核实实际加载的 D3D11/DXGI
  及其依赖，不直接套用 Linux 的 rpath 或 SPICE 补丁。
- UTM #8002（https://github.com/utmapp/UTM/issues/8002）：
  macOS 后端选错、无法启动渲染 worker，也会出现设备 Code 0 而
  `RESOURCE_CREATE_BLOB` 反复失败、黑屏；该问题已于 11 月 12 日关闭。
  原修复涉及 macOS Rosetta 检测，不适用于 Android，但说明设备状态
  正常不足以证明宿主渲染后端可用。
- viogpu-wddm #21（https://github.com/utmapp/viogpu-wddm/pull/21）：
  11 月 17 日合入。将 3D primary 的 scanout 判断由非零地址改为
  资源存在，避免启动时重复发送 `SET_SCANOUT` resource 0。
  本地 `d25bb08` 的 `TryPromoteFlip` 已有 `if (res != NULL)` 修复，
  不能把重复应用此补丁当成当前闪黑的解决方案。
- Mesa #8（https://github.com/utmapp/mesa/pull/8）：
  11 月 17 日合入的 Venus/WDDM2 修复处理 cookie、`RES_INFO UserVa`
  和按资源 ID 映射，解决 Vulkan ring shmem 初始化失败。它沿用
  Neptune D3D transport 的现有方式，不是当前 D3D11 的直接修复。
  本地 KMD 已有 cookie 优先解析及 `ResourceMapBlobSync`；仍须追踪
  当前 blob 是否创建、命中了哪个 allocation、宿主返回什么结果。
- viogpu-wddm #8（https://github.com/utmapp/viogpu-wddm/issues/8）：
  旧版出现 XAML 图标存在而文字缺失。11 月 16 日评论确认复用
  EVENT query 提前报告完成的问题在配套新版 guest/host 上不再复现，
  对应 guest `42f07158aed`、host `211dd051`，但未重新验证原菜单循环，
  另一个 fence Wait 顺序问题仍独立存在。图标错乱只能作为同步问题
  的排查线索，不能据此断定同一根因。

下一步优先取得当前 Android 的 `RESOURCE_CREATE_BLOB` 请求、后端
返回值和完成响应，再区分 guest allocation/open、宿主 context/库加载、
共享窗口及 fence 同步。此次查阅没有替换驱动或重启客户机。

## 2026-11-20 UTM v0.6 原包启动蓝屏与来宾侧绕过

Android 端已把来宾驱动统一回 UTM 官方 `viogpu3d-arm64x-signed` v0.6
（`oem3.inf`，Turing Software，微软 WHCP 签名），并移除三套
`WindowsiOS Experimental` KMD。正常模式重启后仍出现
`SYSTEM_THREAD_EXCEPTION_NOT_HANDLED`，失败模块为 `dxgmms2.sys`，与前述
v0.6 转储的 `VIDMM_GLOBAL::InitPagingProcessVaSpace` 空指针一致。此时
故障发生在 `viogpu3d` 的资源 blob、ring 和 `SUBMIT_3D` 路径之前，不能
归因于 Android 3D 后端。

UTM 上游 issue #9 和 #14 对同一 `0x7E / C0000005` 记录了来宾注册表绕过：

```text
HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers
  DisablePagingContextGpuVa = 1
```

该值不修改已签名 KMD、INF、CAT 或用户态驱动，应优先于本地分页段补丁。
设置后仍需通过正常模式启动、DXGI VirtIO 适配器枚举、D3D11 设备创建、
blob/ring 初始化、桌面显示和连续重启验证。若继续在 3D 命令发送前触发
同类 `dxgmms2` 蓝屏，则需等待 UTM 上游的新版签名驱动；后端修复无法
覆盖该失败点。
