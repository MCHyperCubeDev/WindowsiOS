# 双向文本剪贴板

运行界面新增“剪贴板：开/关”，默认开启，开关保存在 App 私有设置中。端口转发仍是底部按钮栏最后一项。只同步第一个文本项，包括中文、emoji、换行和空文本，不同步文件或图片。

Android 只有在虚拟机界面启动且取得窗口焦点时读取、更新系统剪贴板；切回界面后补同步。后台不通过输入法、辅助功能或悬浮窗绕过系统限制。手机后台时，Windows 助手暂停提交文本。后端的前台有效期为 3 秒，由界面每 750 ms 刷新，避免界面异常退出后仍保持同步。

WinanVMAgent 1.4.0 保留 LocalSystem 命令服务，并在当前控制台登录用户会话启动同一个原生 ARM64 EXE 的 `--clipboard-session` 模式。助手用隐藏消息窗口作为 Win32 剪贴板所有者，使用 `CF_UNICODETEXT`；服务用 Job Object 管理其生命周期，服务停止、更新或会话改变时关闭助手。无需新增驱动、固定局域网 IP 或端口映射。

助手通过现有固定网关 `http://10.0.2.2:8769/clipboard` 与 Android 后端交换数据，沿用 Bearer token 和 agent 请求头。UTF-8 文本用 Base64 封装，单次最多 64 KiB。后端只保留内存中的最新值，不写剪贴板历史或正文日志。用每次后端启动的 epoch 和递增 revision 处理重连及并发更新；相同值不反复回传。Windows 写入前在持有剪贴板锁时再次检查序列号，避免网络请求期间的新复制内容被覆盖。

Android 前台发现旧原生 agent 时会排队自我更新。更新只重启 Windows 服务，不重启 Windows；若 agent 离线，待其恢复后处理。已安装 Windows 服务的虚拟机不需要重新安装驱动。手机 APK 需覆盖安装后重新进入虚拟机。

验证：`ClipboardStateTest` 覆盖 Unicode、换行、空文本、防回传、旧版本冲突、前台有效期和大小限制；Windows 原生 `--clipboard-self-test` 覆盖 Unicode/emoji、CRLF 转换、路径/引号、空文本及大小限制。该命令不改写用户系统剪贴板。完整双向系统剪贴板同步需在 Windows 登录且 Android 虚拟机界面前台时验证。
