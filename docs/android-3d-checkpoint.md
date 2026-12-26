# 跨进程 3D checkpoint 实现边界

更新：2026-11-28。完整 3D 保存：未实现。本文记录实际源码核查，不把软件 2D checkpoint 或进程内挂起称为 3D 持久化。

## 2026-11-28：资源与绘制续帧

用户要求的最终行为是保存整个 VM 后可退出进程，再恢复原有 3D 程序继续运行。实现归属虚拟机设备和图形后端；不能要求用户关闭 3D 程序、卸载显卡或按程序适配。以下进展只证明其中一段链路，完整整机保存仍未通过。

- 已在 Neptune 创建归档中接入 D3D11 device/immediate context、四类普通 buffer、受限 Texture2D、VS/PS 的原始 DXBC、默认 Texture2D render-target view。资源采用真实 GPU staging 回读，保存当前数据而非仅保存初始数据；纹理逐行去除宿主 pitch。
- immediate context 记录逻辑 shader/view IDs、topology 和最多 16 个 viewport；恢复先重建 device/resources/shaders/views，再恢复 bindings。档案验证对象依赖、对象种类和同 device 关系，拒绝错绑或缺失 ID。shader 字节深拷贝，导出失败或临时归档释放不能破坏运行对象的副本。
- 生产 dispatcher 的白名单目前仅允许已覆盖的创建、VS/PS 绑定、单 render target、viewport、triangle-list Draw、clear/release 等受限命令；其他命令继续标记不可保存。纹理仍限单 mip、单 slice、非 MSAA 的 RGBA/BGRA 32-bit color；没有放行 shared/external/query/deferred 等状态。
- **真实 Android 已通过的是资源阶段**：`build/android/fusion-p0/d3d11-test-run.log` 中进程 21598 导出、进程 21617 导入，四种 usage 的 buffer/texture 数据一致，包含 GPU clear 后的颜色与非紧密输入行距；每个创建步骤失败后原 ID 表回滚。
- **Windows 本机真实 D3D11 GPU 已通过新增的续帧阶段**：独立 export/import 进程，保存前先画红色验证着色器，再 clear 成绿色写入归档。新进程恢复绿色纹理和原 VS/PS/view/viewport/topology，直接 `Draw(3,0)`，全部 63×37 像素变为红色；未重新运行 guest 创建或绑定逻辑。每步真实 COM 创建失败回滚、缺失 bound shader ID 拒绝也包含在测试中。
- **生产命令解码器也已通过独立进程续帧**：`desktop/tests/native/test_neptune_checkpoint_wire.c` 通过真实 Neptune wire 创建 device/texture/view/shader 并绑定，不在测试侧手动注册对象；进程 39772 保存后退出，进程 50296 导入，直接解码下一条 Draw，32×24 像素由保存的绿色变为 shader 颜色。之后发送未覆盖的 IASetInputLayout，保存被拒绝且输出零字节。证据 `build/android/fusion-p0/pipeline11-wire.log`；统一测试脚本也包含此项。
- 新的 **Android ARM64 续帧探针已在 USB 真机通过**：VM 停止时，独立 export/import 进程经 DXVK/Turnip 恢复四类 buffer/texture、原 guest IDs 和受限 pipeline，恢复后直接 Draw 的像素断言通过，每步真实 COM 创建失败回滚也通过。证据 `build/android/fusion-p0/pipeline11-device-usb.log`。首次运行发现 shell 的缓存根目录不可写，测试现显式设置独立 `XDG_CACHE_HOME`；修复后完整重跑通过。USB 由端口 5038 的 ADB 服务持有，测试脚本新增 `-Serial`、`-Port` 参数，统一入口可用 `scripts/test_neptune_checkpoint.ps1 -AndroidDevice -Serial 385885c -Port 5038`。本地证据仍为 `build/android/neptune-d3d11-checkpoint/{archive-validation,windows-export,windows-import}.log`。这项真机测试也不等于整机快照验收。
- 档案测试覆盖合法 roundtrip、父子关系和跨 device 错绑、DXBC 长度/chunk 边界、viewport NaN/尺寸、全部文件前缀截断、逐字节损坏，以及每个创建位置的逆序回滚。Android renderer 整体编译链接通过；现有 Windows Neptune 的 11 项解码/像素/共享纹理/fence/清理回归通过。

**整机剩余工作**：ring 的冻结和原位置重建、virtio/shared-memory 资源和映射、reply streams、COM alias/引用关系、feedback/event/多队列同步，以及普通桌面使用的其余对象与状态。`hv_virtio_gpu_snapshot_check` 和提交后 dirty 保护仍保留；当前普通 Windows 会话仍不可跨进程保存，未把局部绘制测试当作修复完成。

创建归档与新增 pipeline helper 已固化在唯一自动应用的 `patches/virgl-neptune-creation-shadow.patch`；已在单独的 upstream 原始文件目录验证整份补丁 apply/reverse，不只验证当前缓存源码可编译。Windows 续帧测试复用原有 native Neptune 构建，Android 测试使用同一生产 context/archive 源码。

之前 VM 消失的现有证据：2026-11-28 19:18:57.544 系统日志记录针对 PID 1384 的 `camopt_kill_event`，19:18:58.169 exit-info 记录 `SIGNALED/status=9`。这次没有部署 APK；日志不足以确认触发系统清理的具体操作。完整记录为 `build/android/fusion-p0/{device-after-d3d11-tests.log,vm-exit-info.txt}`。真机测试脚本现在先检查 CLI 的运行状态；VM 在运行则退出测试，不主动停止 VM。

## 当前可验证能力

- 挂起保留当前进程 RAM 与宿主 GPU 对象，不自动调用客体助手卸载显卡。
- 软件 2D 的 RAM、CPU、设备和显示状态可以持久保存；合成 ARM64 客体已通过不同进程保存、恢复和执行后续指令。
- `hv_virtio_gpu_snapshot_check` 检测不支持的宿主对象和未静止的 GPU 工作。检查不 reset、不 unmap、不释放资源。
- `tests/test_live_snapshot.c` 验证不支持的 3D 保存不会替换之前的 checkpoint，也不修改当前 CPU/RAM；之后仍能读取原恢复点。
- 恢复头显式记录 Neptune/Venus 协议；启动前检查协议是否一致，底层恢复也会在替换 RAM 前再次拒绝不匹配的协议。协议位组合及拒绝后 CPU/RAM 不变均有测试。
- 已连接 ARM64 手机，原生合成 2D 客体在真实 Android 的两个进程间完成保存与恢复并执行下一条指令。Neptune mock-context 真机测试随后也在两个独立进程间保存、恢复了两个原上下文 ID/参数，并继续执行客体指令。设备临时目录曾报告 ENOSPC，改用本轮已确认的专用目录后测试完成；可执行文件与依赖库必须来自相同构建。以上不等同于真实 Windows/手机 3D 验收。

## Neptune 第一阶段进展

主端已记录 CTX_CREATE 的原始 ID、capset flags 与完整 64 字节 debug name。CTX_DESTROY/reset 释放记录；任何 SUBMIT_3D opcode（包括失败或截断请求）都会将会话标记为尚不支持迁移。当前仅允许未提交命令、无资源的 pristine Neptune 上下文持久化。

快照现在写 CTX2 段（仍读取旧 CTX1 pristine 元数据）：每个上下文包含原始创建参数、contract tag、归档长度及 renderer 导出字节，归档总量上限 256 MiB。导出在写 RAM 前完成，拒绝重复 ID、其他 capset、截断数据及非法标志组合。恢复在原 GPU owner worker 执行 context_create_with_flags，不放行客体队列；失败销毁本轮已创建的上下文。它不使用旧宿主指针。

验证包括 owner-thread/失败回滚/guest descriptors 保持不变的 Host I/O 回归，以及两个独立 ARM64 进程保存和恢复原上下文 ID/创建参数后继续执行客体指令。后者使用 mock renderer，证明文件格式与主端重建流程，不代表实际 Neptune GPU 完整状态验收。APK 已构建通过。

渲染器创建记录基础保存在 `patches/virgl-neptune-creation-shadow.patch`，构建脚本自动应用。它从真实 factory/default-adapter D3D12 device/fence 创建入口记录 guest ID、GUID、父对象依赖与创建参数，使用固定小端字节格式归档；未覆盖对象、pending/失败创建、多注册身份或缺失依赖均拒绝导出。独立归档测试通过 ASan/UBSan 与 exec 跨进程读取，变更的四个编译单元通过 Android NDK 编译。归档重放现在支持完整预校验、按依赖顺序创建、失败逆序回滚。内部 `npt_context_import_creations` 已接入真实 factory/default-device/fence COM 创建调用，严格校验 IID/type/kind 与 flags，注册原 guest IDs；失败移除 object/identity 两类映射并释放本轮引用。真实生产 context 配合 mock COM 的 ASan/UBSan 测试验证了成功重导出、每步失败、失败非空输出、成功空输出、identity 别名及旧状态保护；Android NDK 编译通过。统一补丁已在隔离的原始基线验证 apply 与 reverse，独立 import 增量仅供审阅，不应与统一补丁重复应用。

render-server 现在有内部 EXPORT/IMPORT_CREATIONS 控制操作，通过 SCM_RIGHTS 传递一个归档 FD。实际控制 owner 拒绝独立 fence socket，renderer 严格拒绝任何 ring、async/sync 后台工作、resource、feedback 或 pending event；仅没有这些活动状态的受限上下文可进入对象归档。FD 必须为当前位置零的普通文件，导出还要求空文件，避免覆盖旧恢复点或保留尾部数据。默认零指纹拒绝操作；Android 构建从 renderer/protocol 源码、交叉编译配置、API 和配套 D3D 库摘要注入非零兼容指纹。指纹变更敏感性、控制协议/SCM_RIGHTS/FD 生命周期和严格上下文状态检查的 Host 测试通过，完整 Android renderer 已编译链接并安装到构建依赖目录。

控制路径与创建记录现合并到唯一自动应用的 creation-shadow 补丁；独立 import/control 增量仅用于审阅，不应重复应用。现在增加了私有 `virgl_renderer_neptune_creation_control` 与 contract-tag 查询 ABI，proxy 使用真实 SCM_RIGHTS 请求控制 worker，direct Neptune 复用严格静止检查；主端加载器仅在两个符号齐全且协议为 Neptune 时启用可选入口。生产 proxy 的真实 socket 测试通过了精确字节、FD/inode/共享位置、worker errno、短包、断线及拒绝时不发送请求；完整 Android renderer 构建并确认两个公开符号。该入口现已接入运行快照 CTX2 段的 owner-thread 导出和恢复；tag 不匹配或 import 失败会销毁本批已创建上下文，未替换客体寄存器前拒绝。Neptune 私有 flags=0 fence 导出通过真实 COM GetCompletedValue 捕获 completed 值，恢复以该值 CreateFence；shared/cross-adapter/non-monitored、device removed(UINT64_MAX)、缺方法及忙状态均拒绝且输出为零字节。生产 mock COM 测试验证了 CreateFence(1234)→Signal(4321)→export→import→GetCompletedValue==4321，Android renderer 完整编译通过。CTX2 的两个24字节 mock 归档也已在真实 Android 的两个独立进程中完成保存、导入及后续客体指令执行。它们是上下文与受限 COM 创建对象重建基础，不包含纹理、shader、命令队列或绘制结果；普通 Windows 活动 3D 会话仍应拒绝持久保存。

## 受限资源与真实 GPU 验证

- Renderer 增加标准 D3D12 flags0 committed upload/readback buffer 创建记录与当前字节捕获。归档 v2 包含有界 payload 与逐 record CRC32，16 MiB/对象、64 MiB/归档。恢复真实 CreateCommittedResource 后 Map/写回/Unmap。production mock COM 测试通过 exec 全新进程恢复并核对全部字节，包含 CRC 损坏、逐前缀截断、Map/创建失败和回滚。
- GPU VA 曝光会让对象（含 COM alias）永久失去本子集保存资格；guest Map/Unmap 同样保守拒绝，避免嵌套映射或客体持有指针被错误恢复。受控 direct-COM 内容恢复证明了资源重建基础，并不意味着普通 guest 资源现已可保存。
- 真实 ARM64 Android + Neptune/vkd3d/Turnip 已验证 device/private fence Signal(7)→export→destroy context→create new context→import→re-export，实际 COM GetCompletedValue 仍为7。归档136字节、原guest IDs/type/parent/tag全部校验，非mock；完整输出在 `build/android/neptune-real-roundtrip.log`，remote_exit=0。随后同一脚本已追加独立进程验证：进程A(pid28367)保存后退出，进程B(pid28378)重新初始化实际renderer并导入，再导出时实际COM fence值仍为7；remote_exit=0。
- Renderer 与四个配套D3D库使用本地同构建版本，隔离目录加载并记录SHA256/contract tag；旧安装库仅保存InitialValue的问题通过严格断言发现后，以新库重测通过。最新renderer与APK构建均成功。

## 实际默认 Neptune 后端的缺口

核查目录是本地构建用源码 `.cache/android/downloads/utm-virglrenderer/src/neptune`，而非假设所有协议都是传统 VirGL。

1. `npt_context.c` 的 `npt_object` 只有 guest ID、类型、宿主 COM 指针、identity 和引用/异步创建信息，没有完整对象创建描述。创建相同 guest ID 不会自然恢复接口别名和 COM 对象身份。
2. `npt_ring.c` 在每条命令执行后发布 head，客体随即可以覆盖这段空间。ring 不是从启动到保存的命令日志；正常 CREATE_RING 还拒绝非零 head/status，需要专用恢复入口。
3. `npt_dispatch.c` 的 EXECUTE_COMMAND_STREAM 和 `npt_cs.c` 的 decoder save/restore 只切换当前解码窗口，不是持久化回放。
4. `npt_feedback.h` 包含宿主 COM 指针、pending list、query context 和 fence target/version。SHM completed slot 是结果缓存，不是可恢复的 Vulkan semaphore 或队列等待。
5. `neptune-protocol/npt_protocol_host_id3d12resource.h` 的 GetGPUVirtualAddress 直接返回宿主值。新进程重建 VkDevice 后原地址不能直接复用，必须稳定虚拟化或有完整且可靠的地址重定位协议。
6. 配套 vkd3d-proton 的 `vkd3d_private.h` 中 resource/allocation 还包含 VkBuffer、VkImage、VkDeviceMemory、布局、绑定和 GPU VA；queue/fence 包含线程、待提交数组、timeline 和 semaphore。guest VRAM 即使共享部分存储，也不包含这些对象的可重建形式。

Venus 同样缺少对象表、ring、队列和 Vulkan 对象的完整迁移实现。当前 `virgl_renderer_*` 接口没有完整上下文导出/导入。不能通过删除保存保护条件来补足这些状态。

## 可实施的首个真实 3D 阶段

先实现严格受限的 Neptune D3D11 checkpoint，而非宣称支持任意 D3D12 会话：

- 只允许单 device、单 immediate context、单 ring；显式白名单为普通 buffer/Texture2D、VS/PS 和基本 pipeline state。
- 从对象创建开始深拷贝创建参数、shader、依赖、guest ID 和别名/引用关系，持续跟踪当前 bindings。不能保存时才尝试从原始宿主指针推导。
- 拒绝 shared/external/sparse/video 资源、未结束 Map、active query、deferred context/command list、异步创建未完成和其他尚未实现的活对象。拒绝必须保留当前进程状态。
- 增加 renderer quiesce，冻结 ring 位置，等待真实 GPU 完成而非仅 head==tail；处理或明确拒绝未完成的跨线程事件。
- 对可变 GPU 资源执行 staging readback，保存每个 subresource 的规范化数据、格式、pitch 和逻辑状态。
- 新进程按依赖顺序重建对象，注册原 guest IDs、上传资源、恢复 bindings，并通过专用入口重建 ring/mapping 和同步状态。
- 两个独立进程测试：保存后结束原进程，恢复时不调用 guest Create* 初始化，直接在已有逻辑对象上继续下一帧 Draw；比较画面与 buffer readback。加入不支持对象、失败重试、截断与兼容性测试。

后续 D3D12 必须先解决 guest 可见 GPU VA/descriptor handle、recording command list、多队列同步、资源状态与 alias，不能把这些当作普通 RAM 数据。完整迁移需要 renderer/render-server 与客体协议配套版本，单改 Android UI 或快照头不能完成。
