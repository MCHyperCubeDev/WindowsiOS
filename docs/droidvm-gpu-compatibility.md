# DroidVM Windows GPU 驱动与当前 Android 后端核对

核对日期：2026-11-24。范围仅限 Windows GPU KMD、D3D11/D3D12 UMD、Windows Mesa 通道、crosvm/rutabaga/virglrenderer 及 Android 呈现接口；未抓取完整模拟器或完整 Mesa/DXVK 仓库。

后续接入状态见 [Android DroidVM / Venus 接入记录](/G:/GitHub/WindowsiOS/docs/android-droidvm-venus.md)。本文及 local-source-sha256.json 保留改造前的核对基线。

**结论：当前后端不能直接替换为这套 DroidVM 驱动。基础 VirtIO-GPU 传输有大量对应实现，但渲染协议不匹配。最早的明确阻断点在 KMD 枚举 capset：我们只提供 Neptune 7，对方只识别 1–6，随后以“没有支持的 capset”退出显卡启动。**

这个结论说明两套栈目前不兼容，不能据此认定现有 UTM 驱动的花屏、黑屏或蓝屏原因。此次没有安装驱动、修改生产后端、编译 APK 或进行手机运行验证。

## 源码和可复核产物

- [选定源码 ZIP](/G:/GitHub/WindowsiOS/build/android/droidvm-gpu-audit/droidvm-gpu-selected-source.zip)：292 个源码/构建/许可文件，原始内容共 3,795,838 字节；ZIP 约 997 KiB。
- [下载清单](/G:/GitHub/WindowsiOS/.cache/android/driver-reference/droidvm-gpu-20261124/manifest.json)：每个文件的仓库、提交、原始 URL、大小、SHA-256。
- [完整性核验](/G:/GitHub/WindowsiOS/build/android/droidvm-gpu-audit/integrity.json)：所有文件均与该提交 tree 中的 Git blob SHA-1 匹配，并复核 SHA-256；下载错误为 0。
- [命令编号比较](/G:/GitHub/WindowsiOS/build/android/droidvm-gpu-audit/command-numbers.json)：自动提取并比较了我们定义的 26 个 CMD 常量，全部与对方对应编号一致；这不验证命令载荷与执行语义。
- [本地后端源码哈希](/G:/GitHub/WindowsiOS/build/android/droidvm-gpu-audit/local-source-sha256.json)：记录核对时工作区的 7 个主要文件，避免把这份报告误用到后续版本。
- 本地源文件位于 `G:/GitHub/WindowsiOS/.cache/android/driver-reference/droidvm-gpu-20261124/`。只作参考，不加入 Android 构建。

| 部分 | 分支 | 固定提交 |
| --- | --- | --- |
| Windows KMD | wingpu | [6ed654f7b9abeb1eb4ab20ece397eed91275bd00](https://github.com/Droid-VM/virtio-drivers-windows-rs/tree/6ed654f7b9abeb1eb4ab20ece397eed91275bd00) |
| D3D11 UMD | wingpu | [cd7a29fb377a6280209d47317c1de6fb10179c95](https://github.com/Droid-VM/virtio-d3d11/tree/cd7a29fb377a6280209d47317c1de6fb10179c95) |
| D3D12 UMD | wingpu | [bc7fe59d518e57d9ae7d0bfc62022ff82dc4159b](https://github.com/Droid-VM/virtio-d3d12/tree/bc7fe59d518e57d9ae7d0bfc62022ff82dc4159b) |
| App 后端配置 | master | [33488301c902124d9ddb09fa04b8126443d83230](https://github.com/Droid-VM/DroidVM/tree/33488301c902124d9ddb09fa04b8126443d83230) |
| crosvm / rutabaga | droidvm | [849e05f12d5c8d4c36af8e15763986d242cd43b5](https://github.com/Droid-VM/crosvm/tree/849e05f12d5c8d4c36af8e15763986d242cd43b5) |
| virglrenderer | droidvm | [899a4e179a5793c5aa86bbf0799b0683c6746422](https://github.com/Droid-VM/virglrenderer/tree/899a4e179a5793c5aa86bbf0799b0683c6746422) |
| Mesa 宿主参考 | droidvm | [cecc0e96d7193c72356a31abb0cc589e4fc0415e](https://github.com/Droid-VM/mesa/tree/cecc0e96d7193c72356a31abb0cc589e4fc0415e) |
| Mesa Windows 参考 | wingpu | [1d9ddc7649aa373fe5d6521c6504bf924e6a7aea](https://github.com/Droid-VM/mesa/tree/1d9ddc7649aa373fe5d6521c6504bf924e6a7aea) |

这些是分别固定的仓库分支快照，**没有证据表明它们恰好组成某一已发布安装包的完整、可复现组合**。Mesa 的 Windows 文件在 `mesa-wingpu/`，与宿主 `mesa/` 分开保存。

## 逐项匹配

“匹配”仅表示列出的字段或调用结构对应，不表示运行结果已兼容。

| 项目 | DroidVM 要求 / 实现 | 我们当前实现 | 判断 |
| --- | --- | --- | --- |
| 1. PCI 基础设备 ID | VirtIO GPU `1af4:1050` | device 16 生成 `1af4:1050` | 基础 ID 匹配；不等于 INF 自动匹配 |
| 2. 安装包 PnP 条件 | 当前 `.inx` 指定 `SUBSYS_11001AF4&REV_01` | GPU 初始化传入 subsystem device `0x0010`、vendor `0x1af4`，即 `SUBSYS_00101AF4` | 模板的完整硬件 ID 不匹配 |
| 3. ARM64 打包 | UMD Makefile 支持 ARM64；KMD dist 脚本有 aarch64 分支 | 客体为 Windows ARM64 | 不能直接使用仓库模板：`.inx` 仍是 `NTamd64`，dist 默认 x86_64，模板替换仅处理日期 |
| 4. 基础 feature 位 | VERSION_1、VIRGL、EDID、RESOURCE_BLOB、CONTEXT_INIT | 3D 后端可用时公布这些位 | 基础交集匹配；不代表启用了 Venus |
| 5. 队列 | control 0、cursor 1 | 两个队列，对应 control/cursor | 编号匹配 |
| 6. PCI 共享窗口 | capability type 8，HOST_VISIBLE ID 1，64 位长度；KMD 无窗口就拒绝启动 | type 8、ID 1、BAR2，窗口 8 GiB | 描述结构匹配；8 GiB 是地址窗口，不是实际独占显存 |
| 7. capset 枚举 | Rust KMD 只识别 1–6；空 mask 返回失败 | 唯一 capset 是 Neptune 7 | **启动阻断** |
| 8. UMD 适配器检查 | 私有 UAPI tag、supports_3d、has_shmem，且须 Venus 4 或 DRM 6 | 当前 Neptune 协议，无 4/6 | **第二层阻断**；KMD/UMD 也必须成套 |
| 9. Renderer 构建 | Venus Vulkan 解码器或 DRM native-context | `neptune=true`、`venus=false`、`drm-renderers=[]` | **所需解码器未构建** |
| 10. Renderer 初始化 | 按模式选择 Venus / DRM context | NO_VIRGL + NEPTUNE + RENDER_SERVER + USE_GUEST_VRAM；检查 capset 7 D3D12 | 初始化路径不匹配 |
| 11. CTX_CREATE | 携带 context_init / capset ID | 转交 context_create_with_flags | 包装匹配，实际 context 类型不匹配 |
| 12. SUBMIT_3D | Vulkan Venus 或 DRM/MSM 命令载荷 | 转交 Neptune renderer | opcode 对应，载荷协议不兼容 |
| 13. 基础资源命令 | CREATE_2D/3D、ATTACH/DETACH、TRANSFER、UNREF 等 | 有相应分发及 renderer 调用 | 可复用传输；资源语义仍需随新 renderer 验证 |
| 14. Blob 创建 | mem/flags/blob_id/size + backing entries | 对应字段传给 resource_create_blob | 结构匹配；不代表支持对方的 DMA-BUF 分配模式 |
| 15. MAP/UNMAP_BLOB | BAR offset、map_info、生命周期 | 有映射、越界约束、解除映射、资源回收 | 部分匹配；对方 arena/pool map_info 扩展未接入 |
| 16. CREATE_GUEST_HANDLE | feature 6、blob flag 0x8；DroidVM Venus/native 配置启用 udmabuf | 未公布该位；没有对应完整 guest backing → DMA-BUF 通路 | 默认配置的重要缺口；不能只补一个 feature 位 |
| 17. BOOT_POOL 扩展 | feature 7，config 16 起，`DVMPOOL1` | config 长度 16，无该扩展 | 可选；KMD 未协商时使用 None，不单独阻止启动 |
| 18. VRAM_BUDGET 扩展 | feature 8，config 48 起，`DVMVRAM1` | 无该扩展 | 可选但应补预算契约；本版 KMD 缺省 HOST3D 为 **16 GiB** |
| 19. 全局 fence | crosvm 将 fence ID 和 ctx_id 传给 renderer | 当前走 global_fence_synchronous；备用异步分支传 request.type | **迁移隐患**：新异步后端不能直接沿用现状 |
| 20. context / ring fence | 根据 INFO_RING_IDX 使用 context_create_fence | 已有 context_create_fence，回包保留 guest fence/context/ring | 调用骨架匹配；GPU 完成时序须端到端验证 |
| 21. RESOURCE_ASSIGN_UUID | 标准资源命令 | 有处理分支，但未公布 RESOURCE_UUID feature | 不应报为“完全缺失”；本版 KMD supported mask 也不要求该位 |
| 22. 显示输出 | GET_DISPLAY_INFO、EDID、SET_SCANOUT/BLOB、CURSOR | 有对应实现，当前 HV_GPU_SCANOUTS=2 | 基础协议对应；不是单屏配置 |
| 23. DMA-BUF 呈现元数据 | crosvm Android FFI 传 offset、stride、modifiers、linear_layout_verified、fourcc | EGL 导入只传 plane0 fd/offset/pitch/fourcc，没有 modifier 字段 | **布局契约缺口**；非线性图像不能按线性缓冲猜测 |
| 24. Windows 共享资源 | WDDM UAPI、KMD allocation/handle、UMD/Mesa transport 配合 | Neptune 自身资源/共享路径 | 必须按整套栈验证；Windows Mesa vdrm 的 Linux DMA-BUF 导出接口仍返回失败，不能据此宣称跨进程共享都已完善 |
| 25. 启动与恢复显示 | 渲染协议与固件 GOP 是不同阶段 | RAMFB 启动与 VirtIO 接管/回退是现有路径 | 更换 3D 驱动不会自动修好蓝色启动菜单 |
| 26. 重置 / 释放 | context、resource、map、fence、scanout 生命周期 | 有 teardown/reset 路径 | 有实现；新后端的恢复、超时、旧回调失效仍需专项验证 |

## 关键判断的直接证据

### 1. 为什么会在驱动启动阶段就失败

路径是：PCI 设备被识别 → 查到共享窗口 → 协商 feature → 读取 num_capsets → 枚举唯一的 7 → `CapsetId::try_from(7)` 返回 INVALID_PARAMETER → 空 mask → `get_capset_infos` 返回 UNSUCCESSFUL → `adapter.start` 的 `?` 返回错误。

- 我们：[capset 固定为 7](/G:/GitHub/WindowsiOS/devices/virtio_gpu.c:956)、[capsets 数量及窗口](/G:/GitHub/WindowsiOS/devices/virtio_gpu.c:1404)。
- 对方：[只接受 1–6](https://github.com/Droid-VM/virtio-drivers-windows-rs/blob/6ed654f7b9abeb1eb4ab20ece397eed91275bd00/gpu-wddm/src/uapi.rs#L256)、[空 mask 失败](https://github.com/Droid-VM/virtio-drivers-windows-rs/blob/6ed654f7b9abeb1eb4ab20ece397eed91275bd00/gpu-wddm/src/queue.rs#L2091)、[启动时传播失败](https://github.com/Droid-VM/virtio-drivers-windows-rs/blob/6ed654f7b9abeb1eb4ab20ece397eed91275bd00/gpu-wddm/src/adapter.rs#L1266)。

这是一条能从源码闭合的失败路径，不需要先猜测显存不足或 Android Surface 故障。但这是对“换装 DroidVM 栈”的预测，**不是当前已装 UTM 栈的故障复现**。

### 2. 为什么不能简单把 7 改成 4 或 6

我们的 [构建选项](/G:/GitHub/WindowsiOS/scripts/build_android_gpu.ps1:450) 关闭 Venus 和 DRM renderer；[初始化](/G:/GitHub/WindowsiOS/devices/virtio_gpu_backend.c:71) 强制 Neptune，并验证 Neptune D3D12 caps。更改对外编号不会生成 Vulkan/DRM 解码器，CTX_CREATE 和 SUBMIT_3D 仍无法按对方载荷执行。

对方的 [UMD 查询](https://github.com/Droid-VM/virtio-d3d11/blob/cd7a29fb377a6280209d47317c1de6fb10179c95/vk_bootstrap.c#L76) 还校验 KMD 私有结构，要求 Venus 或 DRM。D3D12 的 [Makefile](https://github.com/Droid-VM/virtio-d3d12/blob/bc7fe59d518e57d9ae7d0bfc62022ff82dc4159b/Makefile) 复用 D3D11 的 vk_bootstrap.c，因此不能通过只换 D3D12 DLL 绕过这层检查。

### 3. 共享内存：窗口、预算和真正的 backing 要分开

- 我们的 [PCI capability](/G:/GitHub/WindowsiOS/devices/virtio.c:49) 与对方 [PCI 解析](https://github.com/Droid-VM/virtio-drivers-windows-rs/blob/6ed654f7b9abeb1eb4ab20ece397eed91275bd00/virtio-drivers/src/transport/pci.rs#L178) 的 type/ID/长度对应。实际 backing 在创建、映射单个资源时分配/绑定。
- 对方 [feature 定义](https://github.com/Droid-VM/virtio-drivers-windows-rs/blob/6ed654f7b9abeb1eb4ab20ece397eed91275bd00/virtio-drivers/src/device/gpu/mod.rs#L436) 与 [可选 config 读取及回退](https://github.com/Droid-VM/virtio-drivers-windows-rs/blob/6ed654f7b9abeb1eb4ab20ece397eed91275bd00/gpu-wddm/src/queue.rs#L2779) 证明 BOOT_POOL/VRAM_BUDGET 不必无条件实现。
- [HOST3D_DEFAULT / segment 大小](https://github.com/Droid-VM/virtio-drivers-windows-rs/blob/6ed654f7b9abeb1eb4ab20ece397eed91275bd00/gpu-wddm/src/process.rs#L95)：缺省 HOST3D 是 16 GiB；BlobMappable 只报告 1 MiB，避免把整个 BAR 再累计进 DedicatedVideoMemory。该数字是预算/报告值，不表示立即分配 16 GiB。
- 对方 [Venus/native 配置](https://github.com/Droid-VM/DroidVM/blob/33488301c902124d9ddb09fa04b8126443d83230/app/src/main/java/cn/classfun/droidvm/daemon/vm/backend/CrosvmBackendInstance.java#L832) 明确依赖 `udmabuf=true` 让 guest-allocated blob 获得宿主 DMA-BUF。我们的 [blob 创建](/G:/GitHub/WindowsiOS/devices/virtio_gpu.c:1196) 转交 iovec/flags 不足以证明这条通道已实现。

### 4. Fence 和图像布局是可借鉴的具体接口契约

对方 [rutabaga fence 路由](https://github.com/Droid-VM/crosvm/blob/849e05f12d5c8d4c36af8e15763986d242cd43b5/rutabaga_gfx/src/virgl_renderer.rs#L581) 将 ring fence 发给 context timeline；源码记录了错发到全局 GL timeline 导致 Venus present 等待不结束的情况。我们的 [回包/fence 路由](/G:/GitHub/WindowsiOS/devices/virtio_gpu.c:297) 已区分 context fence，但全局 fence 当前立即完成；备用异步分支的第二参数是 request.type，对方使用 ctx_id。切换异步后端前需修正并实测，不能直接断言它造成了现有花屏，因为当前配置没有走该分支。

而且，所抓 DroidVM virglrenderer 的全局 `virgl_renderer_create_fence` 实现将 ctx_id 标为 UNUSED。因此这个参数差异目前只能记为 API 契约不一致，不能单凭它预测该版本一定挂起；真正需要验证的是所选后端的提交完成与 timeline 语义。

对方 [Android import_resource](https://github.com/Droid-VM/crosvm/blob/849e05f12d5c8d4c36af8e15763986d242cd43b5/gpu_display/src/gpu_display_android.rs#L449) 明确将 modifier 和 linear-layout 验证信息传给 native FFI。我们的 [EGL DMA-BUF 导入](/G:/GitHub/WindowsiOS/android/native/gpu_present.c:158) 没有这些字段。若 renderer 导出的资源不是线性布局，需要保持/传递它的真实布局，或者明确转换成可读线性 staging；不能只改 fourcc。

这里只核实到了 crosvm 的 FFI 调用接口，没有把该 native FFI 的完整外部实现及其手机测试结果作为已验证证据。

### 5. 安装包与内部 UAPI 也需要成套

[KMD INF 模板](https://github.com/Droid-VM/virtio-drivers-windows-rs/blob/6ed654f7b9abeb1eb4ab20ece397eed91275bd00/virtio_wddm_rs.inx) 的架构与硬件 ID 限制、[dist.sh](https://github.com/Droid-VM/virtio-drivers-windows-rs/blob/6ed654f7b9abeb1eb4ab20ece397eed91275bd00/dist.sh) 的默认架构，均不能直接等同于可用于我们客体的 ARM64 安装包。UMD 支持 ARM64 编译不等于整套 INF/SYS/CAT 已准备好。

[Windows Mesa vdrm transport](https://github.com/Droid-VM/mesa/blob/1d9ddc7649aa373fe5d6521c6504bf924e6a7aea/src/virtio/vdrm/vdrm_wddm.c) 使用 D3DKMT、WDDM 私有 tag、ContextInit、BlobMap 等；[Meson 选择](https://github.com/Droid-VM/mesa/blob/1d9ddc7649aa373fe5d6521c6504bf924e6a7aea/src/virtio/vdrm/meson.build) 在 Windows 下替换 Linux transport。KMD 的 UAPI 头应由同一版本生成，不能混用 UTM Neptune UMD。该文件的 dmabuf 导入/导出接口仍返回失败，这只说明那组 Linux 风格接口不能直接使用，不足以否定所有 Windows NT 共享句柄路径。

## 可实施的衔接顺序

1. **保持当前 Neptune 路线时**：不换 DroidVM 驱动。先借鉴其 fence 完成语义、真实布局元数据、共享资源生命周期和显存预算设计，逐一对照当前 renderer 的实际契约。此路不要求增加 Venus/DRM 命令协议。
2. **要支持 DroidVM 驱动时**：新增可选择的独立后端模式，先实现真正的 Venus 4 或 DRM 6 renderer，再公布对应 capset；匹配 ContextInit、blob backing/import、map_info、per-ring fence 和 scanout 元数据。
3. DRM/MSM 路线还需要 native-context 到 Android KGSL/DRM 的实际设备访问和解码适配；不能因为同是 Snapdragon 就视为现成可用。Venus 路线也需核实 Vulkan 外部内存、同步与扩展支持。
4. 接着完成 ARM64 KMD + UMD + Mesa ICD + INF/CAT 成套构建、PnP 匹配和显存预算限制；不在现有 Windows 磁盘上盲换包。
5. 最后在独立测试磁盘验证：KMD 启动 → 单设备 clear/draw/readback → 跨设备/跨进程共享与 keyed mutex → DWM/搜索/设置 → Edge 硬件加速 → 多屏与重启/恢复。同步采集客体截图、后端资源与手机呈现，才可定位伪影发生在哪一层。

性能上，对方 D3D11 使用 DXVK/Triton、D3D12 使用 vkd3d-proton，并加载客体 Vulkan ICD。将更多图形逻辑放入 Windows 客体，可能增加我们软件 JIT 的客体 CPU 负担；这是架构推断，尚未测量，不能据此承诺提速。GPU native-context 也不等于 CPU 硬件虚拟化。

## 本轮完成边界

已完成选定源码下载、固定提交、完整性核验和上述字段/调用链静态核对。没有声称 DroidVM 的分支快照已能在本项目编译或运行，也没有声称已找出旧伪影根因。所有生产实现保持原样。
