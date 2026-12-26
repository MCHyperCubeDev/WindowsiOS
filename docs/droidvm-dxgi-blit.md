# DroidVM DXGI Blt 修补

本轮核对的是已准备好的 Windows ARM64 D3D11 UMD 源码，不是 Android
virglrenderer。`virtio_wddm_blt1()` 原来在 Stretch / Convert 分支仅记录
TODO，却返回成功；Resolve 分支还会继续执行普通 Copy。

`patches/droidvm-dxgi-gpu-blit.patch` 修补三个文件：DXGI DDI 调用、
DXVK C 接口声明和 GPU 绘制实现。实现复用 Triton 的预编译全屏三角形
着色器，通过目标 viewport 和源 UV 矩形执行缩放或格式转换，并保存和恢复
调用方 pipeline 状态。缺少 SRV / RTV bind 时使用临时纹理；数组源转换成
普通 Texture2D，MSAA 源先 resolve。Resolve 与普通 Copy 改为互斥。

## 在当前准备好的源码树重建

```powershell
.\scripts\build_droidvm_d3d11.ps1
```

脚本先检查补丁是否已应用，否则检查并应用补丁，然后增量构建并核对 PE
架构为 ARM64。源码树必须已有本项目此前的私有 Vulkan loader 和 WDDM
适配；该脚本不负责获取或重建整套依赖，也不替代 KMD / Mesa 构建。
补丁不匹配时会停止，不覆盖已有改动。

本轮包版本为 `101.0.0.6`，基于 `101.0.0.5` 保留 KMD、Mesa 和 D3D12，
替换 D3D11 UMD 后重新签名并生成 CAT。安装包位于
`build/android/droidvm-gpu-arm64-blit-20261125.zip`。

## 验证边界

ARM64 构建和 Inf2Cat 已通过；准确的客体安装及桌面状态以当次日志为准。
此补丁没有改变 PresentLocalCopy 默认值，也没有证明方块字、彩边、
本地 DWM 圆角或云母缺失就是由该接口引起。

本次局域网 agent 安装回执见 `build/android/gpu-blit-install-live.json`：
ZIP 哈希与全部客体签名检查通过，PnP 发布名为 `oem7.inf`，
当前显示设备版本为 `101.0.0.6`、状态 OK，安装命令退出码为 0。
Windows 已接受正常重启命令；这份安装回执不能证明重启后的可见画面正常。

每次 Blt 仍创建绘制状态，有性能成本。非 identity rotation 返回
E_NOTIMPL；任意 typeless 格式重解释等路径尚未覆盖。不能用已有的
clear/copy、共享内存或字体 mask 探针 PASS 代替真实窗口验收。

## 最低精度算术对照

用户反馈 `101.0.0.6` 重启后画面没有改善。客体检查确认 DWM 加载的新
D3D11 UMD 哈希与该包一致；当前一个显示适配器、一个 Generic PnP Monitor，
设备错误码为 0。大号锁屏时钟仍出现条带状字形缺损。

新增 `patches/droidvm-full-precision-diagnostic.patch` 提供对照开关：
`VIRTIO_WDDM_FORCE_FULL_PRECISION=1` 时，外层 DDI 不再报告最低精度支持，
DXVK 编译选项也不再启用最低精度的 16 位浮点和整数算术。
原有转换指令、纹理位深和纹理格式保持原有语义；不能把这项对照称为
整个图形管线改用 FP32。

精度对照包带有 `Set-DroidVM-Precision.ps1`：

```powershell
.\Set-DroidVM-Precision.ps1 -Mode Full
.\Set-DroidVM-Precision.ps1 -Mode Native
```

每次切换后需要正常重启 Windows。Full 模式可能增加着色器计算开销。
开关在 shader compile flags 决定阶段生效，随后最低精度 lowering 使用
32 位路径。无论对照结果如何，都需要以同一锁屏或真实窗口的画面判断，
而不是以安装成功或已有 mask 探针 PASS 判断。

`101.0.0.7` 精度对照包已完成 ARM64 构建、测试签名、CAT 生成及
manifest 文件哈希核验，并通过局域网提交安装。安装任务
`39704a4d3a4d4f22b8e4a3fc9783d506` 尚无回执，期间 agent 心跳中断。
尚未确认该包安装完成、开关生效或精度对照后的可见画面。

后续 agent 回连后，`.7` 安装任务回传的是重新执行时目录已存在的错误。
另一次客体查询确认设备已使用 `101.0.0.7`，但
`VIRTIO_WDDM_FORCE_FULL_PRECISION` 的 Machine 值为空，因此用户随后
提供的损坏锁屏截图不能当作“FP32 模式无效”的实测。

## MinF10 阶段接口修复

用户提供的外部修复记录指出 `min10float` 的阶段接口归一化遗漏。核对
本地源码后确认 `SignatureEntry::getScalarType()` 将 MinF16、MinI16、
MinU16 归一化为 32 位，却漏掉 MinF10，与该函数声明的接口约定不符。
Codegraph 确认该方法用于阶段 IO 变量声明及 passthrough shader 生成。

`patches/droidvm-minf10-signature.patch` 增加
`eMinF10 -> eF32` 的归一化；保留 `getRawScalarType()` 和算术最低精度。
该补丁已接入 `scripts/build_droidvm_d3d11.ps1`。

回归命令：

```powershell
.\scripts\test_dxbc_signature.ps1
```

测试使用实际 dxbc-spirv 的 SignatureEntry，核对七种类型的阶段标量、
向量类型和保留的原始算术类型。修复前 MinF10 用例失败，
修复后全部通过。该 CPU 测试不验证锁屏、DWM 或 GPU 像素。

当前源码已有基于源码内容、目标、编译器和编译参数的版本生成器；
无需重写。新包 `101.0.0.8` 的 UMD 已确认嵌入新版本
`umd-42bf7f62f763605085e05f6351a4ad9efa2f3c0e68c5e58da1e3afd2961125f5`，
使原有 IR 缓存版本检查能够拒绝旧缓存。精确安装脚本将精度开关设为
Native，避免把全精度实验与本轮接口修复混在一起。

`.8` 的 ARM64 构建、签名和 Inf2Cat 已完成，ZIP SHA-256 为
`14359AC44A2A29DDA05E2350B398E5175E4303D15CAAE6BA243AD34BDC8A7D39`。
安装任务为 `505c6ee2cbe24da987c4666a93373ba4`，提交后再次观察到
agent 心跳中断；安装完成、重启后的实际模块及画面均待确认。

## 上游案例与当前显示设备

UTM 相关的
[XAML 文字损坏 issue #8](https://github.com/osy/kvm-guest-drivers-windows/issues/8)
记录了 Query 提前报告完成及跨设备 Fence Wait 顺序问题。前者后来经过
复测确认已修复，后者在该讨论中仍未解决。此案例说明应核对完成语义；
当前 Triton QueryGetData 已转发到 DXVK GetData，并把 S_FALSE 转为
WASSTILLDRAWING，因此不能直接移植该 issue 的 Neptune 修复。

客体 PnP 实查日志为 `build/android/gpu-display-drivers-live.json`：
驱动仓库保留七个 Display 包，但连接中的显示设备只有一块 DroidVM，
选中的包为 `101.0.0.7 / oem8.inf`，其它候选均为 Outranked。
实体电脑查询另有 Intel Arc 和 GameViewer Virtual Display Adapter；
不能将这两个宿主电脑设备与手机虚拟机的显示适配器混为一谈。

RDP 与本地画面不同只能作为显示路径差异的线索，不能单独证明硬件加速
或证明本地使用 Microsoft Basic Display。圆角、云母和损坏字形仍须
通过实际窗口及本地画面验收。

## ResourceConvert 回调衔接

后续源码核对发现 `ResourceConvert` 和 `ResourceConvertRegion` 在
DDI 函数表中指向空的 VOID stub，调用后不会复制任何资源。
微软对 ResourceCopy 回调的说明明确将这两个入口包含在资源复制契约中：
https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3d10umddi/nc-d3d10umddi-pfnd3d10ddi_resourcecopy

`patches/droidvm-resource-convert.patch` 将 11.0 表中的两个入口分别接到
现有 `tritonResourceCopy`、`tritonResourceCopyRegion`。11.1 及后续表
将 region 入口覆盖为 `tritonResourceCopyRegion_11_1`，以保留 CopyFlags
并匹配该版本的回调签名。这里补的是资源复制契约，不是任意颜色空间转换；
DXGI Stretch / Convert 仍走此前独立的 GPU Blt 路径。

该补丁已接入构建脚本；ARM64 构建通过，移除了原先掩盖签名差异的空
stub 和回调类型强制转换。候选包为
`build/android/droidvm-gpu-arm64-convert-20261125.zip`，版本 `101.0.0.9`，
SHA-256 为 `0B59DFE1A3EBE3F229900BDF01B1A7DC34B2A8DAD281F5B4EB2A2419A85D6A38`。
它保留 MinF10 修复和现有可选精度对照开关。该包尚未提交客体安装，
避免与尚无回执的 `.8` 安装任务重叠。

当前仍未取得这些入口在故障窗口中的实际命中记录，也未验证补丁后的
锁屏、文字、窗口圆角、云母和本地显示。不能据此声称已找到全部伪影根因。

最新两次宿主采样保存为 `build/android/gpu-convert-runtime-blocker.txt`
及 `build/android/gpu-convert-runtime-blocker-second.txt`。两次观测相隔约
47 秒，GPU 命令均为 954、显示更新均为 113、磁盘操作均为 76700，
但 helper 调用增加 109488 次，不能据此断言整个客体停止执行。
GPU fence 队列为空也不能证明 Windows 或驱动正常。
客体进程上报已中断约 15 分钟，`.8` 安装任务仍无结果。
后续应先恢复 Windows/agent，核对安装结果及真实画面；继续叠加驱动安装
无法消除这项验收阻塞。

## 客体验收清单

1. 先通过调试台查询 `.8` 的安装回执 `505c6ee2cbe24da987c4666a93373ba4`，
   核对当前 `1af4:1050` 适配器的版本与状态，不在旧任务未明时重新投递。
2. 正常启动后，在客体管理员 PowerShell（或以 LocalSystem 运行的调试台）
   核对 DWM 实际加载的 DLL。若有多个会话，以手机本地桌面对应的会话为准：

   ```powershell
   Get-CimInstance Win32_VideoController |
     Where-Object PNPDeviceID -match 'VEN_1AF4&DEV_1050' |
     Select-Object Name, DriverVersion, ConfigManagerErrorCode
   Get-Process dwm | ForEach-Object {
     $process = $_
     $process.Modules | Where-Object ModuleName -eq 'dx11um_virtio.dll' |
       ForEach-Object {
         [pscustomobject]@{
           Session = $process.SessionId
           Path = $_.FileName
           SHA256 = (Get-FileHash -LiteralPath $_.FileName -Algorithm SHA256).Hash
         }
       }
   }
   [Environment]::GetEnvironmentVariable('VIRTIO_WDDM_FORCE_FULL_PRECISION', 'Machine')
   ```

   以候选包 `manifest.json` 中 `dx11um_virtio.dll` 的已签名文件哈希为准，
   不用构建目录中的未签名 DLL 哈希进行比对。精度开关保持 Native（Machine
   值为空或为 `0`）。未观察到预期 DWM 模块时，不把驱动版本或探针通过当作
   本地合成路径验收通过。
3. 在手机本地逐项复测 Explorer 菜单、右下角时钟、锁屏大字及窗口阴影。
   若 `.8` 仍有同样异常且安装已结束，再部署 `.9`，重启后重复同样检查。
   同一个画面在客体截图和 Android 显示输出上的差异可辅助区分客体绘制与
   宿主呈现问题，不用 RDP 画面代替本地验收。

重新构建后，`build_droidvm_d3d11.ps1` 还会核对生成头文件与 ARM64 DLL
中的 DXVK 缓存指纹。`.8` 与 `.9` 的 DXVK 指纹相同是预期结果：`.9` 改的是
外层 DDI 回调，两个包仍可通过不同的已签名 UMD 文件哈希区分。
