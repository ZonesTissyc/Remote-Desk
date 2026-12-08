# Go 中转与 Web 管理后台

Go 程序同时提供 TLS 字节中转入口和 HTTPS 管理后台。前端由 Vue 和 Vite 构建，构建产物嵌入 Go 程序。配置及 SQLite 数据保存在运行目录。

## 配置文件

从仓库的 `relay/relay.example.json` 复制一份配置。

```json
{
  "relayListen": ":8443",
  "adminListen": "127.0.0.1:8444",
  "tlsCert": "certificates/relay.pem",
  "tlsKey": "certificates/relay.key",
  "database": "relay.sqlite",
  "adminUser": "admin",
  "adminPasswordEnv": "REMOTE_DESK_ADMIN_PASSWORD"
}
```

| 字段 | 默认值 | 含义 |
| --- | --- | --- |
| `relayListen` | `:8443` | 桌面两端接入地址，TCP 与 KCP（UDP）共用端口号 |
| `adminListen` | `127.0.0.1:8444` | 管理后台及管理 API 的 HTTPS 地址 |
| `tlsCert` | 必填 | PEM 证书文件 |
| `tlsKey` | 必填 | 对应的 PEM 私钥文件 |
| `database` | `relay.sqlite` | SQLite 文件 |
| `adminUser` | `admin` | 后台管理员账号 |
| `adminPasswordEnv` | `REMOTE_DESK_ADMIN_PASSWORD` | 存放后台密码的环境变量名称 |

证书、私钥和数据库的相对路径以配置文件所在目录解析。监听地址及管理员相关字段须为非空，未知 JSON 字段会导致启动失败。监听地址、证书、数据库及管理员配置在启动时读取，修改后重启生效。

后台密码从指定环境变量读取，长度至少 12 字节。管理员登录使用该账号密码，桌面连接使用后台创建的 API Key。

需要在其他机器的浏览器打开后台时，将 `adminListen` 改成该服务器可达地址，例如 `0.0.0.0:8444`。桌面端始终需要访问 `relayListen` 的 TCP 端口。使用 KCP 时，两台桌面客户端还需能访问中转的同号 UDP 端口。

## TLS 证书

两个监听入口共用配置中的证书。服务最低 TLS 版本为 1.2，Windows 7 Schannel 使用 RSA 证书的兼容路径已完成联调。

桌面端提供两种验证方式。

| 启动配置 | 行为 |
| --- | --- |
| 自定义服务器未配置指纹，环境变量也为空 | 使用 Schannel 常规证书验证，服务端名称应匹配证书且证书链受当前 Windows 信任 |
| 中转设置保存了指纹，或通过 `REMOTE_DESK_TLS_SHA256` 覆盖 | 按服务端叶证书 SHA-256 指纹验证，适用于自签名证书联调 |

「阿里云武汉」预设自带该中转的证书指纹。两端选择预设后填 API Key 即可检测连接。高级设置里的指纹留空时使用预设值，手工填写可覆盖预设值。

首次连接遇到不受信任的证书链时，桌面端会尝试读取服务器的证书指纹供用户核对。管理员应通过可信渠道提供指纹。用户确认一致后点击「信任并继续」，程序保存指纹并发起新连接，验证通过后才发送 API Key。已保存的指纹不匹配时，连接失败，用户需要向管理员核实并手动更新指纹。

为测试环境生成包含实际 DNS 名称的自签名证书。在运行目录执行，先将示例域名替换为两端实际使用的名称。

```sh
mkdir -p certificates
openssl req -x509 -newkey rsa:2048 -nodes -days 30 \
  -keyout certificates/relay.key -out certificates/relay.pem \
  -subj "/CN=relay.example.com" \
  -addext "subjectAltName=DNS:relay.example.com"
chmod 600 certificates/relay.key
openssl x509 -in certificates/relay.pem -noout -fingerprint -sha256
```

使用 IP 地址连接时，证书 SAN 应含相应的 `IP:地址`。浏览器使用自己的证书信任机制，自签名证书需在核对后按测试环境的方式处理信任。

指纹由证书 DER 内容计算。需要预先配置或换证时，在两端的「中转设置 → 高级设置」中粘贴 OpenSSL 输出中等号右边的内容并保存，GUI 会移除冒号和空白。也可在启动前通过环境变量传入去冒号的 64 位十六进制字符。

```powershell
$env:REMOTE_DESK_TLS_SHA256 = Read-Host "输入已核对的证书 SHA-256 指纹"
& .\RemoteDesk.exe
```

被控端使用同样的环境变量，再运行 `RemoteDeskHost.exe`。证书更新后相应更新指纹。GUI 的保存操作会持久化地址、API Key 和当前指纹，再次直接启动可继续使用。

## 命令行启动

先按构建文档生成 Go 程序，把配置、证书和私钥放到目标运行目录。在该目录启动。

```sh
read -r -s -p '管理员密码 ' REMOTE_DESK_ADMIN_PASSWORD
printf '\n'
export REMOTE_DESK_ADMIN_PASSWORD
./relay serve --config ./relay.json
```

Windows 中转主机可在 PowerShell 中使用如下方式启动。

```powershell
$credential = Get-Credential -UserName admin -Message "输入后台管理员密码"
$env:REMOTE_DESK_ADMIN_PASSWORD = $credential.GetNetworkCredential().Password
.\relay.exe serve --config .\relay.json
```

PowerShell 中填写的用户名提示用于输入密码，后台实际用户名取自 JSON 的 `adminUser`。登录密码保留在子进程环境中。

日志写入标准错误，启动后输出实际中转和后台监听地址。前台运行可用 Ctrl+C 停止。启动失败时检查端口占用、证书路径、私钥匹配、密码长度和数据库目录权限。

## Linux 常驻部署

以下为部署示例，目录、服务用户及权限按实际环境准备。把可执行文件、`relay.json` 和证书放到 `/opt/remote-desk`。数据库可配置为服务用户可写的独立数据目录。

在 `/opt/remote-desk/environment` 中设置后台密码，并限制该文件的读取权限。

```text
REMOTE_DESK_ADMIN_PASSWORD=替换为管理员密码
```

创建 `/etc/systemd/system/remote-desk.service`。

```ini
[Unit]
Description=Remote Desk relay and administration
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=remote-desk
Group=remote-desk
WorkingDirectory=/opt/remote-desk
EnvironmentFile=/opt/remote-desk/environment
ExecStart=/opt/remote-desk/relay serve --config /opt/remote-desk/relay.json
Restart=on-failure
RestartSec=3
UMask=0077

[Install]
WantedBy=multi-user.target
```

安装 unit 后执行。

```sh
sudo systemctl daemon-reload
sudo systemctl enable --now remote-desk.service
sudo systemctl status remote-desk.service
sudo journalctl -u remote-desk.service -n 50 --no-pager
```

更新程序或配置后使用 `systemctl restart remote-desk.service`。停止服务使用 `systemctl stop remote-desk.service`。重启会结束在线共享，两端需要重新发起连接。

## 后台操作

浏览器访问配置的 HTTPS 地址。管理员登录有效期为 8 小时，服务重启后需要重新登录。

在「传输设置」中选择 TCP 或 KCP（UDP），然后点击「保存」。后台设置保存在 SQLite 中，初始值为 TCP。选择「跟随后台」的主控在新连接时采用这个设置，主控手动选择的协议优先。KCP 需要新版主控和被控端，任一端无法经 UDP 接通时会尝试 TCP。两种数据通道均使用同一 TLS 证书。

新版中转可协调 IPv4 和 IPv6 TCP 直连。中转监听 IPv4 时也能交换 IPv6 候选地址。直连需要被控端的临时端口可达。开发或部署时可按环境配置入站规则。直连失败时，主控尝试按上述协议中转。

### API Key

创建时填写名称，完整 Key 只在本次创建响应中展示。数据库保存 SHA-256 哈希、前缀、名称、创建时间、最近使用时间和撤销状态。

两端各自用有效 Key 接入同一个中转，即可用配对码建立会话。撤销被控端使用的 Key 会结束该 Key 登记的共享。撤销主控端使用的 Key 会断开持有该 Key 的主控隧道和关联文件流。同一共享中的其他主控可继续连接。

### 在线会话

显示被控端名称、所用 Key、主控连接数、共享时长和当前隧道流量。页面每 3 秒刷新，管理员可点击「结束共享」。

主控数包含已接入的直连与中转会话。共享时长从被控端登记时开始。流量统计中转实际转发的在线桌面流量，某个主控断开后，它的流量在历史记录中查看。

### 使用记录

每条记录对应一条主控隧道，包括开始、结束、方向流量和断开原因。开始时间取自主控发起配对的时刻。数据连接退出时写入 SQLite，连接建立前失败的尝试可能只有日志或前端错误提示。

流量为中转实际拷贝的 RDP 应用数据字节，直连的桌面流量为零。TLS 封装、TCP/IP 开销和控制握手不计入该数值。

界面把记录时间转换为浏览器本地时间。日期筛选按 UTC 解释，并按记录的开始时间匹配。结束日期包含该日，查询返回最新 200 条。

## 数据和运行边界

SQLite 中的 API Key 和历史记录可跨重启保留。在线配对、配对码、待接入凭证和管理员登录会话保存在内存。备份数据库时先停止服务再复制，或使用支持 SQLite WAL 一致性备份的工具。

历史用量在连接退出时写入，服务崩溃或强制结束时的在途用量可能丢失。服务中转和后台 API 面向当前的小规模演示需求，进程级访问数、登记数、磁盘配额和多实例协调仍需完善。
