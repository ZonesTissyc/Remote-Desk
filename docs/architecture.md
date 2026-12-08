# 架构与协议

## 三端职责

| 部分 | 主要实现 | 职责 |
| --- | --- | --- |
| 主控端 | `desktop/src/app/main.cpp`、`desktop/src/session/screen.cpp`、`desktop/src/transport/connection.cpp` | Win32 配对界面、RDP Viewer 容器、本地回环监听、TLS 中继 |
| 被控端 | 同一套桌面源码，通过 `REMOTE_DESK_HOST` 构建角色 | 桌面共享、连接登记、按实际监听地址接入 RDP、分配键鼠权限 |
| Go 中转 | `relay.go`、`main.go` | TLS 接入、Key 校验、配对码路由、独立隧道和字节计数 |
| Web 后台 | `web/src/App.vue`、`admin.go`、`store.go` | 浏览器管理界面、HTTPS API、Key 和用量持久化 |

`desktop/src/transport/relaystream.cpp` 管理 Windows TCP 和 Schannel TLS 流，同目录的 `kcpsocket.cpp` 负责 KCP 的 UDP 收发。`desktop/src/app/preferences.cpp` 管理两种桌面角色各自的设置，API Key 通过 DPAPI 保存。`desktop/src/ui/strings.rc` 保存主要 UI 文案。

## 连接流程

```mermaid
sequenceDiagram
    participant C as 主控端
    participant G as Go 中转
    participant S as 被控端
    S->>S: 用户点击「开启共享」
    S->>G: TLS REGISTER，携带 Key、主机名和 invitation
    G-->>S: OK，返回 8 位配对码
    loop 共享在线
        S->>G: PING
    end
    C->>G: TLS JOIN，携带主控的 API Key 和配对码
    G-->>S: OFFER，一次性接入凭证
    S->>S: 接到 invitation 内的本机 IPv4 监听口
    S->>G: 新建 TLS ATTACH 连接
    G-->>S: OK
    G-->>C: OK，返回 invitation
    C->>C: invitation 地址改为本机回环监听，Viewer Connect
    C->>G: 主控数据隧道
    G->>S: 被控数据隧道
    S->>S: RDP 组件输出画面并处理键鼠
```

被控端登记用一条控制连接，每个主控另有一组独立的数据连接。主控的 Viewer 连接自己进程建立的回环端口，被控端的数据泵连接到系统 invitation 提供的实际监听地址。Windows 组件负责桌面编码、解码及键鼠处理。

Go 按主控建立独立双向数据泵。多个主控各自进行 RDP 会话协商，共享同一个被控端桌面共享对象。每条数据隧道关闭时，关闭相应的两端连接并记录用量。

## 握手格式

当前协议版本为 `RD1`。所有外部连接先建立 TLS，再交换以 LF 换行结束的文本行。字段用空白分隔。主机名和 invitation 先用 UTF-8 编码，再做不带填充的 Base64URL 编码。

下面的尖括号字段表示占位符。

```text
被控登记连接 -> 中转
RD1 REGISTER <api-key> <hostname-base64url> <invitation-base64url>

中转 -> 被控登记连接
OK <pair-code>

被控登记连接 -> 中转
PING

主控连接 -> 中转
RD1 JOIN <api-key> <pair-code>

中转 -> 被控登记连接
OFFER <one-time-token>

被控数据连接 -> 中转
RD1 ATTACH <one-time-token>

中转 -> 被控数据连接
OK

中转 -> 主控连接
OK <invitation-base64url>
```

两个数据连接收到成功响应后进入双向字节转发，后续字节按原顺序传递。读取握手时已经缓存的后续数据也进入转发。RDP 内容由两端解析，Go 在转发阶段统计方向字节数。

### 剪贴板与文件传输

桌面端通过 RDP 虚拟通道交换纯文本、文件发送请求和接收确认。被控端仅向持有键鼠控制权的主控授予通道权限。

支持桌面直送的被控端会通告该能力。主控窗口收到拖入文件后发送桌面保存请求，被控用户确认后，接收端在当前用户的桌面保存文件。

接收方确认后，双方建立独立 TCP/TLS 连接，发送 `RD1 FILE <api-key> <pair-code> <transfer-token> <SEND|RECV>`。随机传输凭证通过 RDP 虚拟通道传递，与当前共享一起使用。中转核对各端的 API Key 属于登记被控端或已接入的主控，将同一凭证的相反方向端点配对。共享关闭或相关 Key 撤销时，中转结束受影响的文件传输。

接收端根据 SHA-256 标识保存在目的目录的临时文件，向发送端报告已写入的偏移。接收完毕后校验整文件并移动到目标路径。中断后可在重新配对的会话中重新发送同一文件并选择原目录，继续写入临时文件。

### KCP 数据通道

新版被控端在 TCP 登记行末附加 `KCP`，新版主控在 TCP 加入行末附加 `AUTO`。当后台选择 KCP 且被控端支持时，中转返回 `USE KCP`。主控向同一个中转端口通过 KCP 建立 TLS 并重新发送普通 `JOIN`。中转经现有 TCP 控制连接发送 `OFFER <one-time-token> KCP`，被控端在 KCP 上建立 TLS 并发送普通 `ATTACH`。无法建立 KCP 时，主控使用 TCP 普通 `JOIN` 回退。两端都使用原有 TLS 证书信任或指纹校验。

KCP 上的握手结束后，TLS 内每条数据帧使用两字节大端长度。长度 0 用于心跳，长度 65535 表示数据方向关闭，普通数据长度最多 32 KiB。中转每 10 秒向两端发送心跳，客户端收到后回送心跳。中转按每个方向的 RDP 数据字节计量。桌面两端到本机 Windows 共享组件的连接仍使用 TCP。

主控手动选择 TCP 时直接使用 TCP 普通 `JOIN`。手动选择 KCP 时在 KCP 的 TLS 通道发送 `RD1 JOIN <api-key> <pair-code> KCP`，请求覆盖后台默认值。服务端仍校验 API Key、配对码及被控端能力。

### IPv4 与 IPv6 TCP 直连

双栈被控端使用 `REGISTER … KCP DIRECT2 <ipv4> <ipv6列表或-> <指纹>` 登记。被控端最多上报两个 IPv6 单播地址，支持 ULA 和公网地址。双栈主控发送 `JOIN … DIRECT2`，接收 `DIRECT2 <邀请> <逗号分隔的端点> <指纹> <凭证>`。中转为本次尝试生成两个独立的一次性凭证。被控端凭 `ATTACH … DIRECT` 登记一个临时 TCP 端口，主控在 TLS 内用另一个凭证向被控端证明本次配对的身份。

中转交错下发两种地址，IPv6 优先，并补充从登记连接观察到的地址。主控按顺序短时尝试，两种地址使用同一个临时端口。主控校验证书指纹，被控端核对配对凭证后才连接 Windows 共享组件。直连成功后，桌面画面、键鼠和 RDP 虚拟通道数据经两端间的 TLS 连接传输。中转保留控制连接，以支持结束共享和撤销 Key。文件内容继续通过独立的中转连接。

直连要求被控端临时 TCP 端口可达。链路本地 IPv6 地址需要接口作用域，当前不会参与协商。旧版客户端和中转可继续使用 `DIRECT` 协商 IPv4。所有候选失败时按原有协议尝试中转。NAT 打洞和会话中的路径切换留待后续。

### 凭证和配对

- API Key 由 32 字节随机数编码后加 `rd_` 前缀，数据库保存其 SHA-256 哈希。
- 配对码在同一中转的在线共享中唯一。两端的 API Key 独立鉴权，主控用配对码查找共享。
- 配对码是 8 位十进制数，可能包含前导零，使用字符串处理。
- OFFER 凭证由 24 字节随机数生成。中转从待接入表取出后即移除，重复 ATTACH 会失败。
- 每次共享最多 8 条正在配对或已接入的主控隧道，RDP invitation 也设置了 8 人上限。

### 时限和限制

| 环节 | 当前值 |
| --- | --- |
| 中转首行握手读取 | 10 秒 |
| 中转响应写入 | 5 秒 |
| 主控等待被控 ATTACH | 12 秒 |
| 被控控制连接心跳 | 每 25 秒发送 PING |
| 中转控制连接读取期限 | 每收到心跳后更新为 75 秒 |
| 主控等待本地 Viewer 接入 | 约 20 秒，允许取消 |
| 首行读取缓冲区 | 32 KiB |
| JOIN 尝试 | 每来源 IP 每分钟 30 次，包含成功尝试 |
| 后台登录尝试 | 独立计数，每来源 IP 每分钟 30 次 |

REGISTER 的主机名解码后须为有效 UTF-8，长度 1 至 128 字节。服务端校验 invitation 为非空有效 UTF-8，桌面端再解释其内容。

### 失败响应

```text
ERR <reason>
```

| reason | 含义 |
| --- | --- |
| `protocol` | 消息格式或字段不符合约定 |
| `key` | Key 无效或已撤销 |
| `code` | 相应 Key 下找不到配对码 |
| `rate` | JOIN 次数达到限制 |
| `full` | 已达共享连接上限 |
| `offline` | 通知被控端失败 |
| `timeout` | 等待数据接入超时 |
| `offer` | 一次性凭证不存在或已经使用 |
| `transport` | 当前模式、被控端能力或 ATTACH 通道与请求不匹配 |
| `unavailable` | 随机数生成或数据库等服务内部操作失败 |

## Web 管理 API

API 位于后台 HTTPS 入口，路径前缀为 `/api/admin/`。请求和有内容的响应使用 JSON，成功的删除和登录、退出返回 204。接口所需字段和列表格式以 `admin.go`、`store.go` 为准。

| 方法 | 路径 | 输入 | 结果 |
| --- | --- | --- | --- |
| POST | `login` | `{"user":"admin","password":"…"}` | 设置登录 Cookie |
| POST | `logout` | 空 | 清除当前登录 |
| GET | `keys` | 空 | Key 元数据列表 |
| POST | `keys` | `{"name":"测试组"}` | 201，返回元数据和一次性的 `token` |
| DELETE | `keys/{id}` | Key 数字 ID | 撤销并关闭其下共享 |
| GET | `shares` | 空 | 在线共享列表 |
| DELETE | `shares/{id}` | 共享字符串 ID | 结束相应共享 |
| GET | `usage` | `key`、`from`、`through` 查询参数，均可省略 | 历史隧道记录，最多 200 条 |
| GET | `transport` | 空 | 当前传输设置 |
| PUT | `transport` | `{"mode":"tcp"}` 或 `{"mode":"kcp"}` | 保存传输设置，返回保存后的设置 |

`key` 为正整数 Key ID，日期为 `YYYY-MM-DD`。未登录访问受保护接口返回 401，跨来源修改请求的 Origin 不匹配时返回 403，后台登录限流返回 429。

Cookie 名为 `remote_desk_admin`，路径为 `/api/admin/`，设置 Secure、HttpOnly、SameSite=Strict，服务端内存有效期为 8 小时。前端和 API 在同一 HTTPS 源上使用。

## 持久化和字节口径

SQLite 保存 API Key、用量和传输设置，开启 WAL，连接池最大连接数为 1。在线共享、待接入表、限流窗口和登录态都保存在进程内存。

`usage` 的 `toHost` 和 `toViewer` 是单条隧道成功写向被控、主控的应用数据字节。在线列表汇总当前仍挂在共享下的隧道。历史记录按隧道退出写入，累计全周期用量时需同时考虑历史和当前隧道，避免重复统计。
