# RemoteDesk 远程桌面

RemoteDesk 用 8 位配对码连接 Windows 桌面。被控端开启共享，主控端输入配对码即可查看和操作对方桌面。

## 特色

- **绿色便携**。解压后直接运行，无需安装。Windows x64 公测版的主控端和被控端单个 EXE 均小于 700 KB。
- **TCP 与 KCP（UDP）**。中转支持两种传输协议，KCP 不可用时可回退到 TCP。
- **IPv4 与 IPv6 P2P 直连**。两端允许直连时优先尝试可达的地址，直连失败后自动走服务器中转。
- **剪贴板共享**。在两端复制粘贴纯文本，可在被控端关闭共享。
- **双向文件传输**。主控端和被控端均可发送文件，由接收方确认。
- **远程 Shell**。被控端授权后，主控端可打开交互式 CMD 终端。
- **中转 Web 管理后台**。通过浏览器管理 API Key、在线会话、使用记录和传输协议。

## 桌面端

| 主控端 · 输入配对码 | 被控端 · 开启共享 |
| --- | --- |
| ![主控端连接窗口](docs/images/controller.png) | ![被控端共享窗口](docs/images/host.png) |

## 中转服务器 Web 后台

![中转管理后台的使用记录页面，截图使用本地测试数据](docs/images/relay-admin.png)

## 使用文档

- [构建与发布](docs/build.md)
- [主控端](docs/controller.md) · [被控端](docs/host.md)
- [中转服务部署与 Web 管理](docs/relay.md)
- [架构、协议与测试文档](docs/README.md)
