<div align="center">

# RemoteDesk

**输入 8 位配对码，就能看到并操作另一台 Windows 桌面。**

解压即用 · 单个 EXE 不到 700 KB · 支持 P2P 直连与服务器中转

![支持 Windows x64/x86](https://img.shields.io/badge/Windows-x64%20%7C%20x86-0078D4)
![桌面端 C++ / Win32](https://img.shields.io/badge/桌面端-C%2B%2B%20%2F%20Win32-00599C)
![中转 Go + Vue](https://img.shields.io/badge/中转-Go%20%2B%20Vue-00ADD8)

</div>

---

## 一分钟理解

两台电脑，一端**共享**、一端**连接**，中间靠一串 8 位数字配对。

| 步骤 | 被控端 | 主控端 |
| --- | --- | --- |
| **① 打开程序** | `RemoteDeskHost.exe`（共享此电脑） | `RemoteDesk.exe`（连接远程电脑） |
| **② 建立配对** | 点「开启共享」，窗口出现 8 位配对码 | 输入对方给出的配对码 |
| **③ 开始使用** | 可随时点「停止共享」断开全部连接 | 点「连接」，对方桌面出现在窗口中 |

两端都接入同一台中转服务器：网络通就直接 **P2P 打洞**，打不通就自动走**服务器中转**。你不需要公网 IP，也不用在路由器上开端口。

## 界面

| 主控端：输入配对码 | 被控端：开启共享 |
| --- | --- |
| ![主控端连接窗口](docs/images/controller.png) | ![被控端共享窗口](docs/images/host.png) |

中转服务自带 Web 管理后台，用浏览器管理 API Key、在线会话、使用记录和传输协议：

![中转管理后台（截图为本地测试数据）](docs/images/relay-admin.png)

## 功能

| 能力 | 说明 |
| --- | --- |
| **绿色便携** | 解压直接运行，无需安装和卸载；x64 公测版两端 EXE 均小于 700 KB |
| **IPv4 / IPv6 P2P 直连** | 两端都允许直连时优先尝试可达地址，直连失败自动回退中转，画面不中断 |
| **TCP 与 KCP（UDP）双协议** | 中转支持两种传输协议，KCP 不可用时回退到 TCP |
| **剪贴板共享** | 两端复制粘贴纯文本；被控端可关闭本机剪贴板共享 |
| **双向文件传输** | 主控端与被控端都能发文件，由接收方确认后落盘 |
| **远程 Shell** | 被控端授权后，主控端可打开交互式 CMD 终端 |
| **Web 管理后台** | 浏览器管理 API Key、在线会话、使用记录与传输协议，随中转服务发布 |

## 开始使用

### 用公测版（最快）

1. 解压 `RemoteDesk-x64-公测.zip`，按角色打开主控端或被控端。
2. 默认已预置「阿里云武汉」中转，两端状态栏显示延迟即表示中转可用。
3. 被控端「开启共享」 → 把 8 位配对码给对方 → 主控端输入并「连接」。

需要连自己的服务器时，点窗口右下角「中转设置」，选择「自定义服务器」，填写中转地址、证书指纹和该中转签发的 API Key。两端填写同一个中转地址。

### 自建中转

1. 按 [中转文档](docs/relay.md) 配置 TLS 证书、数据库路径和管理员账号，启动服务。
2. 浏览器打开管理后台（默认 `https://relay.example.com:8444/`），登录后创建 API Key。完整 Key 只在创建时显示，请立即保存。
3. 两端「中转设置」填入同一个中转地址（如 `relay.example.com:8443`），以及该中转签发的有效 API Key。两端可共用一个 Key，也可各用一个。

> 首次从源码运行，需要先按 [构建与发布](docs/build.md) 生成桌面端和 Go 中转程序。

## 文档

| 文档 | 什么时候看 |
| --- | --- |
| [构建与发布](docs/build.md) | 环境依赖、x64/x86 编译、前端构建、公测包签发 |
| [主控端](docs/controller.md) | 配置中转、输入配对码、查看与控制桌面、远程终端 |
| [被控端](docs/host.md) | 开启共享、复制配对码、多人权限、停止共享 |
| [中转与管理后台](docs/relay.md) | 配置文件、证书、命令行启动、部署与后台操作 |
| [架构与协议](docs/architecture.md) | 三端职责、连接流程、握手消息、管理 API |
| [测试与已知限制](docs/testing.md) | 已验证结果、复现步骤、故障排查、待完成项 |
| [窗口拖动卡顿排查](docs/performance.md) | 小包发送延迟对照与修正记录 |
| [文档索引](docs/README.md) | 全部文档的目录结构与首次使用清单 |

## 从源码构建

环境：CMake 3.21+、VS 2022（含 C++ ATL 组件）、Node.js 20.19+/22.12+、Go 1.26+。

```powershell
# 桌面端（x64，可换 -A Win32 构建 32 位）
cmake -S desktop -B desktop/build/x64 -G "Visual Studio 17 2022" -A x64
cmake --build desktop/build/x64 --config Release

# 中转 Web 后台（先生成 relay/web/dist，Go 编译时嵌入）
cd relay/web; npm.cmd ci; npm.cmd run build; cd ../..

# 中转服务
cd relay; go test ./...; go vet ./...; go build -trimpath -o build/relay.exe .
```

产物：`desktop/build/x64/Release/RemoteDesk.exe`（主控端）、`RemoteDeskHost.exe`（被控端）、`relay/build/relay.exe`（中转）。详细参数、交叉编译和公测包流程见 [构建与发布](docs/build.md)。

## 目录结构

```text
desktop/
  src/app/        程序入口、CLI、本地配置
  src/session/    桌面共享、画面查看、文件传输、命令执行
  src/transport/  中转连接、TCP/TLS、KCP
  src/ui/         绘图辅助、资源 ID、界面文案
relay/
  main.go         命令行入口与配置
  relay.go        配对与字节中继
  admin.go        Web 管理接口与静态文件
  store.go        SQLite 持久化
  web/            Vue 管理后台（构建产物嵌入程序）
docs/             使用、部署与架构文档
```

## 说明

- 桌面端用系统 Windows Desktop Sharing 组件采集画面，UI 由 Win32/GDI+ 实现，静态链接 MSVC 运行库，目标系统为 Windows 7 及以上。
- 实测覆盖：Windows 7 x64 被控端、Windows 11 主控端；32 位系统与其他版本见 [测试文档](docs/testing.md)。
- 文档里的域名、地址、账号均为部署示例。本机测试机信息保存在本地 `可调用的主机清单.md`（已 Git 忽略）。
