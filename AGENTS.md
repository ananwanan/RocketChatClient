# AGENTS.md

> 本文件是 AI 编码代理（Agent）在本仓库中工作的指导手册。开始任何任务前请先阅读本文件，
> 以及 `docs/` 目录下的开发计划与里程碑文档。

## 项目概述

**RocketChatClient** 是一个基于 **MFC（Microsoft Foundation Classes）** 的 Windows 桌面客户端，
用于连接 [Rocket.Chat](https://rocket.chat) 服务器，提供类似官方桌面端的聊天体验：
登录、频道/私聊列表、消息收发、实时推送、文件上传等。

- 服务器端协议：Rocket.Chat **REST API**（`/api/v1/*`），实时消息通过 **DDP/WebSocket** 接入。
- 客户端平台：Windows 桌面（x64），仅支持 Windows 10 及以上。

## 技术栈

| 项目 | 选型 | 说明 |
|------|------|------|
| IDE / 编译器 | Visual Studio 2022，MSVC (v143) | 主工程 C++20 和 C17，原测试工程 C++17 |
| UI 框架 | MFC（基于对话框的 App） | 主窗口为主对话框或基于 CDialogEx 的视图 |
| HTTP 客户端 | WinHTTP（异步） | 封装 `CHttpClient` 类，禁止阻塞主线程 |
| JSON 解析 | nlohmann/json 3.12.0 | src/OfflineDeps.props 设置头文件目录，代码写 `#include <nlohmann/json.hpp>` |
| 实时协议 | WebSocket + DDP（里程碑 M4） | **WinHTTP WebSocket API（Windows 8+ 内置，无外部依赖）** |
| 消息缓存 | SQLite 3.55.0 / FTS5 | core/storage/HistoryStore，默认登录期间保存 |
| 消息预览 | cmark-gfm 0.29.0.gfm.14 | 原生气泡文本，保留原文 |
| 日志 | spdlog 1.17.0 与 fmt 12.2.1 支持的 `CLogger`（文件 + 输出调试） | 日志写入 `%APPDATA%\RocketChatClient\logs\` |
| 配置 | JSON 配置文件 | `%APPDATA%\RocketChatClient\config.json`（服务器地址、记住密码等） |

## 目录结构（规划）

```
Rocket/
├── AGENTS.md                  # 本文件
├── docs/                      # 设计文档、开发计划、里程碑
├── third_party/               # 第三方库（nlohmann/json 等，不允许修改源码）
├── src/
│   ├── RocketChatClient/      # MFC 工程主目录（.vcxproj 所在地）
│   │   ├── core/              # 与 UI 无关的核心层
│   │   │   ├── api/           # RocketChatClientApi：REST 接口封装
│   │   │   ├── net/           # CHttpClient（WinHTTP 封装）、WebSocket
│   │   │   ├── model/         # 数据模型：Channel、Message、User
│   │   │   ├── ddp/           # DDP 协议（M4 引入）
│   │   │   └── util/          # CLogger、CConfig、字符串/时间工具
│   │   ├── ui/                # MFC 界面层
│   │   │   ├── LoginDlg       # 登录对话框
│   │   │   ├── MainFrame      # 主窗口
│   │   │   ├── ChannelListCtrl# 频道/私聊列表
│   │   │   ├── MessageListCtrl# 消息列表（自绘）
│   │   │   └── ...
│   │   └── app/               # CWinApp 派生类、全局初始化
│   └── tests/                 # 单元测试（core 层不依赖 MFC，可独立编译测试）
└── build/                     # 构建输出（不入库）
```

**分层铁律：`core/` 层严禁 include 任何 `<afx*.h>` / MFC 头文件**，必须可独立编译，
以便单元测试和未来跨平台复用。core 通过回调/事件（`std::function`）向 UI 层通知结果。

## 构建方式

```powershell
# 使用 MSBuild（开发者命令行）
msbuild src\RocketChatClient\RocketChatClient.sln /p:Configuration=Debug /p:Platform=x64

# 或使用 CMake（若采用 CMake 工程，见 docs/01-开发步骤.md 的说明）
cmake -B build -A x64
cmake --build build --config Debug
```

- 工程文件：优先 `.vcxproj`（MFC 项目模板）；如引入 CMake，需保证两种构建方式均可用。
- 目标平台：x64；字符集：Unicode；运行时库：`/MD`（Debug 为 `/MDd`）。
- 构建产物与中间文件一律输出到 `build/`，不污染源码目录。

## 代码规范

1. **命名**
   - 类：`CPascalCase`（MFC 风格），core 层新类用 `PascalCase`（如 `RocketChatClientApi`）。
   - 成员变量：MFC 风格匈牙利前缀（`m_` + 类型前缀，如 `m_strServerUrl`）；core 层用小驼峰 `mLowerCamel`。
   - 函数/方法：`PascalCase`；常量/宏：`UPPER_SNAKE_CASE`。
   - 文件与类名一致：`ChannelListCtrl.h/.cpp`。
2. **线程模型（重要）**
   - HTTP/网络请求一律异步（WinHTTP 异步句柄 + 消息循环等待或完成端口），**UI 线程永不阻塞**。
   - 网络回调不直接操作 UI；通过 `PostMessage` / `std::function` 投递到 UI 线程处理。
   - core 层内部数据用互斥锁保护；禁止在持有锁时调用 UI 代码。
3. **错误处理**
   - REST 调用必须检查 HTTP 状态码与响应体 `success` 字段；失败统一抛 `ApiException`（core 层）
     或返回 `Result<T>`，由调用方提示用户。
   - 所有异常不得逃逸到消息循环；边界处（回调入口）必须捕获。
4. **注释与文档**
   - 公开接口写中文 XML 文档注释（`///`），core 层关键流程需有注释说明协议细节。
   - 与 Rocket.Chat 服务端的接口约定变化时，同步更新 `docs/` 下对应文档。
5. **提交规范**
   - 每次提交前，必须使用仓库根目录的 `.clang-format` 对本次提交中所有新增或修改的 C/C++ 源文件和头文件执行整文件格式化，遵守 `.clang-format-ignore`，不要格式化无关文件。
   - 在仓库根目录执行 `clang-format --style=file -i <文件列表>`，检查差异并重新暂存本次改动，再对同一批文件执行 `clang-format --style=file --dry-run --Werror <文件列表>`，检查通过后方可提交。部分暂存的文件须核对暂存内容，避免夹带其他修改。
   - 提交信息格式：`类型: 摘要`，类型 ∈ {feat, fix, docs, refactor, test, chore}。
   - 一个提交只做一件事；不要混入格式化改动。

## Agent 工作守则

1. **先读文档再动手**：任务开始前阅读 `docs/01-开发步骤.md` 与 `docs/02-开发里程碑.md`，
   确认当前任务属于哪个里程碑、是否有前置依赖未完成。
2. **小步提交**：按开发步骤文档的任务粒度实现，每完成一个可验证的小目标即停止并汇报，
   不要一次性生成整个里程碑的全部代码。
3. **保持分层**：新增代码必须遵守上面的目录结构与分层铁律；core 层代码需附单元测试。
4. **优先复用成熟第三方库，必须支持离线编译**。开发或改进公式排版、图片处理和 UI 控件时，
   有满足功能、平台、许可和离线要求的成熟库就直接复用或引入，无需逐项确认，不重复实现已有能力。
   自写代码限于业务逻辑、必要的适配和现有方案无法覆盖的功能。
   固定版本或提交，将必需的源码、传递依赖、生成文件、资源和许可证一并纳入 `third_party/`，
   不修改上游源码。在 `docs/01-开发步骤.md` 登记，按 `docs/05-离线依赖与消息缓存.md`
   更新清单和工程引用。仅安装声明的工具链后，主工程和测试工程的 Debug、Release x64
   均须能在断网、无包缓存的环境中从源码重新生成。
5. **同步更新文档**：改变架构、接口或里程碑进度时，更新 `docs/` 下相应文档并在
   里程碑文档中勾选已完成项。
6. **验证优先**：每次代码改动后必须能通过构建（`msbuild ...`）；涉及 API 调用时用
   真实/模拟 Rocket.Chat 服务器验证，不要只靠"看起来对"。
7. **安全**：不得把用户密码、authToken 写入日志或提交到仓库；配置文件中的凭据需说明
   存储方案（如 Windows DPAPI / Credential Manager）。

## 参考

- 开发步骤：`docs/01-开发步骤.md`
- 开发里程碑：`docs/02-开发里程碑.md`
- Rocket.Chat REST API：<https://docs.rocket.chat/api/rest-api>
