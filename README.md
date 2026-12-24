# RocketChatClient · Rocket.Chat 4.8 内网桌面客户端

这是 Windows 10/11 x64 的 MFC 客户端源码。目标服务端为 Rocket.Chat 4.8.x，接口按 4.8.0 源码核对。交付范围覆盖原规划 M3 至 M6 的客户端代码、安装脚本和运维文档。本次按要求未编译、未运行测试、未连接内网服务器，也未生成 EXE 或安装程序。原里程碑中的早期测试记录只对应原工程。

## 本版改动

- SQLite 从 3.37.0 升至 3.55.0，已参与主工程编译。新增消息缓存、会话预览和本地搜索。
- nlohmann/json 从 3.9.1 升至 3.12.0。日志接入 spdlog 1.17.0 和 fmt 12.2.1，修正消息头的时间显示。
- cmark-gfm 0.29.0.gfm.14 将 Markdown 转成原生气泡文本。复制和编辑保留原文，重复显示的普通消息行会复用上次的解析和布局结果。
- 五项依赖的源码和许可证都在 [third_party](third_party/NOTICE.txt)。为便于内网维护，同时提供 SQLite 合并源码和完整源码树。见 [离线依赖与消息缓存](docs/05-离线依赖与消息缓存.md)。

## 在 Visual Studio 打开

1. 安装 Visual Studio 的“使用 C++ 的桌面开发”、MSVC v143 x64/x86、对应版本的 MFC 和 Windows 10/11 SDK（含 C++/WinRT 头文件）。VS 2026 可并行安装 v143，或在本地选择匹配的工具集与 MFC。
2. 打开 `src\RocketChatClient\RocketChatClient.sln`，将 `RocketChatClient` 设为启动项目。选择 **Release | x64**，生成主项目即可。
3. 运行 `build\x64\Release\RocketChatClient.exe`。Release 使用静态 MFC 和 /MT，Debug 延续动态 MFC 和 /MDd。源码为 UTF-8，构建不调用 NuGet、vcpkg 或在线下载。

也可在开发者 PowerShell 中进入本目录运行以下命令。脚本只生成主项目，不执行测试工程。

```powershell
.\Build.ps1
.\Build.ps1 -Configuration Debug
```

## 登录和操作

- 输入服务器根地址，例如 `https://chat.example.lan`。若服务器部署在子路径，保留该子路径。无需填写 `/api/v1` 或 `/websocket`。为兼容旧内网，省略协议会按 HTTP 处理，建议显式填写 HTTPS。内网 CA 证书需要先在 Windows 中受信任。
- “记住我”使用当前 Windows 用户的凭据管理器。下次启动尝试上次使用的服务器。左下角“切换服务器”会注销并返回登录框。每个服务器地址保留最近一个用户名及独立的记住选项。切换前先发送需要保留的草稿。
- 左侧按公开频道、私有分组、私聊显示当前账号的会话。输入关键字进行筛选。输入完整用户名并点击“新私聊”可发起或重新打开私聊。点击“频道目录”可浏览公开频道，预览、发送等权限由服务器判定。在线标记绿色表示在线，黄色表示离开，红色表示忙碌，灰色表示离线或状态未知。

| 操作 | 用法 |
|---|---|
| 发消息 | Enter 发送，Shift + Enter 换行。切换房间会保留本次会话的草稿 |
| 发送失败 | 在原会话点击“重试”，先确认上一次是否已送达，再选择重发、丢弃或保留 |
| 浏览历史 | 滚轮向上加载旧消息，每页请求 50 条。阅读历史时新消息不强制滚动，点击“回到最新”返回 |
| 处理消息 | 在消息上右键可复制、在线程中回复。自己的消息可编辑或确认删除。Esc 退出回复或编辑 |
| 文件 | 点击“文件”或拖入文件，确认文件名与目标。右键含本站上传链接的消息可另存为 |
| 搜索 | Ctrl + F 聚焦输入框。Enter 在线搜索，Ctrl + Enter 本地搜索已缓存的消息与附件名。点击“更多”翻页，Esc 返回 |
| 消息缓存 | 右下角“工具”可开启或关闭当前账号的跨次登录缓存，也可单独清空缓存 |
| 刷新 | F5 立即触发会话列表及当前消息同步。左下角显示推送连接状态 |
| 诊断 | 使用右下角“工具 → 诊断与转储”查看转储目录。只有选择文件并确认发送，才会把转储作为附件发至当前会话 |

默认实时推送与 REST 补偿同步并用。当前会话每 5 秒请求增量，会话列表每 30 秒刷新。网络可达性、服务端限流及代理都会影响延时。只有本窗口在前台且已滚动到当前会话末尾时才提交已读。后台新消息使用 Windows 通知，受系统权限、专注模式和服务端通知策略影响。创建通知失败时尝试闪烁任务栏。首次触发通知时，直接运行的版本可能会创建开始菜单快捷方式。

## 本机数据

默认目录为 `%APPDATA%\RocketChatClient\`。

| 路径或位置 | 内容 |
|---|---|
| `config.json` | 服务器、历史、用户名、各服务器配置、轮询间隔和记住选项。无密码和登录令牌 |
| Windows 凭据管理器 | 每个地址使用独立的 `RocketChatClient:server:` 前缀条目。取消“记住我”并成功登录后删除对应密码 |
| `avatars\` | 按服务器、账户和发送者隔离的缩略图，磁盘缓存有效期 24 小时 |
| `logs\` | 按天生成的运行日志。排障时请先检查并遮盖内网地址、用户名和用户 ID |
| `dumps\` | 未处理异常时尽力写入的小型转储，可能包含敏感内存。默认不上传 |

本地消息缓存默认只在当前登录期间保留。手动开启跨次登录缓存后，已订阅的非加密会话会使用 %LOCALAPPDATA%\RocketChatClient\history\ 下的账号独立数据库。消息正文等使用 Windows DPAPI 保护，房间 ID、消息 ID 及时间仍为明文。关闭该选项会删除当前账号的数据库。缓存预览可能滞后，仅供查看和复制。失败队列及草稿仍只保留在当前登录会话内。

可以退出后编辑 `messagePollIntervalSec` 和 `unreadPollIntervalSec`，范围为 1 至 3600 秒。切换服务器和退出会取消未完成的文件传输。另存的附件由用户自行保管。

## 生成安装包

只在制作安装程序的开发机安装 Inno Setup 6.3 或更高的兼容版本。Inno Setup 是构建工具。项目运行不依赖它。

```powershell
.\Build.ps1 -Installer
# 如自动检测失败，可指定编译器位置
.\Build.ps1 -Installer -IsccPath 'C:\Program Files (x86)\Inno Setup 6\ISCC.exe'
```

安装包输出到 `build\installer\RocketChatClient-2.0.0-x64.exe`，安装范围为当前 Windows 用户。开始菜单快捷方式带 AppUserModelID，可选桌面快捷方式。以下为生成安装包后的静默操作示例。

```powershell
Start-Process -Wait -FilePath '.\build\installer\RocketChatClient-2.0.0-x64.exe' -ArgumentList '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART'
Start-Process -Wait -FilePath "$env:LOCALAPPDATA\Programs\RocketChatClient\unins000.exe" -ArgumentList '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART'
```

卸载前退出所有客户端实例。卸载脚本会清理本用户的客户端凭据、配置、应用日志、头像缓存、本地消息数据库、应用生成的转储及安装的快捷方式。自选目录中的附件、单独拷贝的便携版和手工存放的其他文件不在清理范围内。

## 适用范围

- 密码登录用于常规账号。没有实现 SSO、交互式二次验证、端到端加密或语音视频通话。已知加密房间会禁用发送。
- 单个文件上限 64 MiB，服务端限制更小时以服务端为准。客户端按完整文件上传，不做断点续传。下载仅处理同站 `/file-upload/` 链接，不跟随跨站重定向。外部对象存储链接请在官方客户端处理。
- 在线搜索依赖服务器的 `chat.search`，线程回复依赖服务器启用线程。通知不提供点击跳转。服务器不提供增量同步时，历史轮询可补新消息，较早消息的变更可能需要重新进入会话。

另见 [4.8 接口与排障](docs/03-RocketChat-4.8.md) 和 [服务端部署指引](docs/04-服务器部署.md)。
