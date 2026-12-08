# 远程桌面系统文档

本项目包含 Windows 主控端、Windows 被控端和 Go 中转服务。Web 管理后台随中转服务发布，负责 API Key、在线共享和使用记录管理。

功能概览和界面截图见 [项目首页](../README.md)。远程终端和主控 CLI 的操作见主控端文档，兼容性与验证范围见测试文档。

## 阅读入口

| 文档 | 内容 |
| --- | --- |
| [构建与发布](build.md) | 环境、依赖、四个 Windows 程序及 Go 服务的构建顺序 |
| [主控端](controller.md) | 配置中转、输入配对码、查看和控制桌面 |
| [被控端](host.md) | 开启共享、复制配对码、多人权限和停止共享 |
| [中转与管理后台](relay.md) | 配置文件、证书、命令行启动、部署及后台使用 |
| [架构与协议](architecture.md) | 三端职责、连接流程、握手消息和管理 API |
| [测试与已知限制](testing.md) | 已验证结果、复现步骤、故障排查和待完成项 |
| [窗口拖动卡顿排查](performance.md) | 小包发送的延迟对照、修正及进一步测量范围 |

## 首次使用

1. 按构建文档生成桌面端及 Go 中转程序。
2. 给中转配置 TLS 证书、数据库路径和管理员账号，启动服务。
3. 用浏览器打开管理后台，登录并创建 API Key，保存完整 Key。
4. 在被控端和主控端的「中转设置」中填写相同的中转地址。每端填写该中转签发的有效 API Key，可以各用一个 Key。
5. 被控端点击「开启共享」，把出现的 8 位数字配对码交给主控用户。
6. 主控端输入配对码，点击「连接」。
7. 被控端点击「停止共享」可结束本次共享及所有主控连接。

桌面端中转地址填写为 `relay.example.com:8443`，管理后台则通过 `https://relay.example.com:8444/` 访问。自签名证书的桌面端配置方法见中转文档。

## 目录

```text
desktop/
  CMakeLists.txt
  src/
    app/                Windows 程序入口、CLI 和本地配置
    session/            桌面共享、画面查看、文件传输和命令执行
    transport/          中转连接、TCP/TLS 和 KCP
    ui/                 绘图辅助、资源 ID 和界面文案
relay/
  main.go               Go 命令行入口和配置
  relay.go              配对和字节中继
  admin.go              Web 管理接口和静态文件服务
  store.go              SQLite 持久化
  relay_test.go         中转自动化测试
  relay.example.json    部署配置示例
  web/                  Vue 管理后台
docs/                   本组文档
```

实际测试机地址和登录命令保存在本地的 `可调用的主机清单.md`，该文件由 Git 忽略。文档中的域名、地址和账号为部署示例。依赖锁定信息以 `relay/go.mod`、`relay/go.sum` 和 `relay/web/package-lock.json` 为准。
