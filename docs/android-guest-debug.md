# Android 虚拟机后台调试

调试版 App 打开虚拟机后，电脑可以通过已连接的 ADB 读取 App 内部采样。不需要 Windows 截图、客体 agent 或 Android 系统录屏。

```powershell
python scripts/vm_display_debug.py --outputs
python scripts/vm_display_debug.py --perf 15 --gpu-trace --live
```

`--outputs` 为每路信号单独保存 PNG：`ramfb` 是固件／基本显示配置指向的缓冲区，`virtio-scanout-0` 是第一个 VirtIO 输出，`virtio-pending-0` 是尚未接管该输出的 VirtIO 缓冲区，`android-surface` 是 App 当前选定来源已提交的画面。`virtio-resource-ID` 是还未绑定输出的二维资源，最多列出 8 个，合计读取至多 32 MiB 原始像素。`outputs.tsv` 记录采样时间、尺寸和状态；未分配显存的资源标为 `no_backing`，不生成黑色占位图。RAMFB 被接管后仍可读取其配置指向的内存，内容可能是旧画面。设备预留两个 VirtIO 扫描输出，当前 `GET_DISPLAY_INFO` 只报告第一个已连接；App 另外提供独立的 RAMFB 标签。Windows 枚举到的逻辑显示器和应用的离屏纹理不会额外产生视频信号。切换说明见 [android-display-sources.md](android-display-sources.md)。

`--gpu-trace` 在 `performance.csv` 外保存 `gpu-events.tsv`；`--live` 约每秒增量显示。事件的 `elapsed_us` 相对追踪开始，除以 1000 后加上 `gpu-trace-start-ms.txt` 的值即可与性能表的 `elapsed_ms` 对齐。围栏用 `arg1` 的内部 token 配对；画面用前两列参数的 generation 和 update 配对。

| 事件 | 参数（从 `arg1` 开始） |
| --- | --- |
| `virtio_response` | 命令、初始响应、上下文、请求标志、客体围栏号、ring |
| `submit_3d` | 上下文、字节数、后端是否报错、提交调用耗时（µs） |
| `attach_backing` | 资源 ID、请求的内存段数、实际收到的段描述字节数、结果（0 成功、1 格式或数量无效、2 内存段无效、3 渲染器拒绝）、失败段序号、失败段大小 |
| `fence_begin` / `fence_end` | 内部 token、上下文、ring、客体围栏号、命令／最终响应 |
| `scanout` | generation、update、来源（0 RAMFB、1 回退 RAMFB、2 VirtIO 2D、3 VirtIO blob）、宽、高、FourCC |
| `blob_flush` / `scanout_clear` | generation、update |
| `dmabuf_import` | generation、FourCC、stride、offset、是否成功、导入 API 是否可用 |
| `egl_error` / `gl_error` | EGL 阶段（1 初始化/绑定、2 提交、3 导入）、错误、generation；GL 为错误、generation、是否导入阶段 |
| `present` | generation、update、路径（0 失败、1 GLES 上传、2 DMA-BUF、3 CPU 拷贝）、绘制、提交、取锁耗时（后三项单位 µs） |
| `dropped` | 本批因缓冲区满而漏掉的事件数 |

这些日志来自宿主虚拟设备及呈现代码；`fence_end` 是向客体送达完成响应时刻，`present` 是 App 向 Surface 提交的结果。

Android App 会优先安装原生 ARM64 服务 `WinanVMAgent`，它以 LocalSystem 身份在 Windows 虚拟机内后台运行，主动向调试桥领取 CMD / PowerShell 命令并回传输出。旧的 PowerShell agent 只保留为兼容入口。VM 页面内的“调试台”会启动 App 内置 HTTP 桥，固定监听 `8769`：

```text
电脑 -> http://手机局域网IP:8769
Windows 客体 -> http://10.0.2.2:8769
```

电脑和客体使用同一个 Bearer 令牌、任务目录和结果目录。这个通道不依赖 ADB；无线调试断开或电脑重启不会让客体 agent 退出。调试台可以提交命令、查看退出码与输出、刷新在线状态，并复制客体首次安装命令或电脑请求示例。

App 内置服务只随虚拟机进程运行。令牌保存在 App 私有目录 `guest-debug/token.txt`，首次安装 agent 的 bootstrap URL 也包含该令牌，不要转发。

推荐安装原生 ARM64 服务而不是长期运行 PowerShell。调试台的“安装原生服务命令”会生成一次性下载命令；客体执行后，安装器把程序放到
`%ProgramData%\WinanVMAgent`，注册名为 `WinanVMAgent` 的 LocalSystem 自动服务并通过 SCM 开机启动。服务使用 WinHTTP 长轮询，任务进程带超时和子进程树清理，不依赖用户登录。服务启动后会迁移旧版安装：删除旧服务和计划任务，移除旧目录、旧引导文件，并清理自更新留下的 `previous`、`next`、`update` 临时程序。

原生服务源码位于 `tools/guest-agent/WinanVMAgent.c`，构建脚本为
`scripts/build_windows_guest_agent.ps1`。每次 Android 构建都会重新生成并打包这个 ARM64 PE。

调试台区分“启动桌面程序”“当前用户脚本”和后台 PowerShell/CMD。桌面程序用登录用户令牌创建，立即回传 PID 与会话号，不等待窗口关闭；后台服务本身仍可在 LocalSystem 下运行。单独输入 `winver` 会自动走桌面启动。用户脚本正常完成后保留其启动的子窗口，超时仍终止任务树。任务显示等待、已领取或结果，心跳每约 3 秒独立更新。旧原生 agent 在首次桌面任务前自动更新；失败会给出版本错误，避免静默在后台会话启动。

WinanVMAgent 1.3.1 还支持通过旧版 App 的 CMD/PowerShell 按钮输入单独的 `winver`，自动切换为直接桌面启动。其他桌面程序使用新版 App 的“启动桌面程序”。需要持续输出和退出码的脚本使用脚本按钮。

电脑不需要 ADB，可以直接使用仓库内的客户端。令牌可由调试台的“复制电脑请求示例”取得，也可以自行保存到环境变量：

```powershell
$env:WINANVM_DEBUG_TOKEN = '<调试台令牌>'
python scripts/guest_debug_client.py --url http://172.23.103.22:8769 status
python scripts/guest_debug_client.py --url http://172.23.103.22:8769 run --shell cmd --command "sc query VioGpu3D" --timeout 30
python scripts/guest_debug_client.py --url http://172.23.103.22:8769 result TASK_ID --wait 60
```

旧版 ADB reverse 服务端仍保留作开发兼容：

```powershell
python scripts/guest_debug_server.py --state-dir build/android/guest-debug serve --bind 127.0.0.1 --adb-reverse
```

Windows agent 固定访问 `http://10.0.2.2:8768`（模拟器的宿主网关），经 Android 回环端口、ADB reverse 到电脑的 `127.0.0.1:8768`。引导下载也使用 `http://10.0.2.2:8768/bootstrap/TOKEN`；下载后的脚本会自动使用这个地址。手机和电脑的局域网 IP 变化不需要修改客体脚本。服务每 3 秒检查一次映射，ADB 重新连上后自动补回；已存在的映射不会重复绑定，以免打断连接。无线 ADB 本身仍需保持连接或重新配对连接，USB ADB 也支持。多个设备时添加 `--serial` 指定设备。

ADB 或电脑服务暂时离线时，agent 保留在后台重试，不会因连接失败退出；客体系统代理不会影响这条调试连接。

也可以直接通过局域网连接，`--bind` 使用电脑当前的局域网 IPv4 地址：

```powershell
python scripts/guest_debug_server.py --state-dir build/android/guest-debug serve --bind 172.23.108.173
```

首次部署：从 `build/android/guest-debug/token.txt` 读取随机令牌，将配置好的脚本下载到虚拟机。下面两行在虚拟机的 CMD 执行，`TOKEN` 替换为该令牌：

```bat
curl -o C:\gpu-agent.ps1 http://172.23.108.173:8768/bootstrap/TOKEN
start powershell -NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File C:\gpu-agent.ps1
```

使用 ADB reverse 时投递命令：

```powershell
python scripts/guest_debug_server.py --state-dir build/android/guest-debug queue --shell cmd --command "sc qc VioGpu3D" --timeout 30
python scripts/guest_debug_server.py --state-dir build/android/guest-debug queue --command-file build/android/check-gpu.ps1 --timeout 120
```

返回的任务 ID 对应 `build/android/guest-debug/results/任务ID.json`。其中有标准输出、标准错误、退出码和超时标记；`status.json` 记录最近一次连接。命令默认在 `C:\GpuDebug` 内执行，权限与启动脚本的 Windows 用户相同。

脚本缓存已执行命令的结果，网络恢复后重传，不重复执行。进程中断时留下的任务会报告中断，需人工判断是否重新投递。每个输出流最多回传 1 MiB，完整输出留在虚拟机 `C:\GpuDebug\任务ID.out` / `.err`。

停止脚本：在虚拟机创建 `C:\GpuDebug\stop`；再次启动前删除该文件。脚本没有开机自启，也不会修改驱动。电脑接收端按 Ctrl+C 退出。

这是临时局域网调试通道，HTTP 不加密，令牌及脚本只应在可信局域网使用。电脑 IP 改变后需更新脚本的 `ServerUrl`。引导下载地址包含令牌，不要分享该地址或配置好的脚本。

## Windows 客户机 DX11 验证

`tests/test_windows_guest_dx11.c` 从 DXGI 枚举并选择 `1af4:1050` VirtIO GPU，
用该适配器创建 Feature Level 11_0 的 D3D11 设备，再核对实际设备身份。
Microsoft Basic Render Driver 在部分来宾中会报告软件标志为零，不能只根据
`DXGI_ADAPTER_FLAG_SOFTWARE` 或 `D3D_DRIVER_TYPE_HARDWARE` 判断成功。
程序逐像素核对清屏、固定顶点的透明混合，以及动态顶点缓冲通过
`WRITE_DISCARD` / `WRITE_NO_OVERWRITE` 上传后的 16 帧绘制。绘制失败时
会输出首个错误像素的坐标和颜色，任一检查失败都会返回非零退出码。

在 Visual Studio 的 ARM64 Native Tools 命令行中构建，输出目录使用已有的 `build/android`：

```bat
cl /nologo /TC /std:c11 /W4 /WX /O2 /MT tests\test_windows_guest_dx11.c /Fo:build\android\dx11-draw-arm64.obj /Fe:build\android\dx11-draw-arm64.exe /link d3d11.lib dxgi.lib d3dcompiler.lib uuid.lib
```

在普通启动后的 Windows 客户机中运行 ARM64 EXE 并检查退出码及 `RESULT: PASS`。
使用 `--warp` 可运行软件渲染对照。若固定顶点通过而动态顶点失败，优先查动态
缓冲区上传和复用。两项都通过后，仍需用 Windows 内截图检查桌面合成。

`--shared` 改跑跨设备共享纹理测试：同一适配器上的两个 D3D11 设备分别写入和回读
BGRA 纹理。旧式共享先通过 event query 等待生产端 GPU 完成。带 keyed mutex 的
NT 句柄先验证消费者是否会被挡住，再分别测试仅用锁和额外等待 GPU 完成两种情况。
每组逐像素核对 16 帧，失败时报告阶段或首个错误像素。`--shared --warp` 是软件对照。
这项测试覆盖纹理交接，还未覆盖 DWM 实际的着色器采样和窗口合成。
