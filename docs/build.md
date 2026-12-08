# 构建与发布

所有命令在仓库根目录执行，单独注明工作目录的段落除外。

## 环境与依赖

| 部分 | 当前要求 | 已使用的构建环境 |
| --- | --- | --- |
| Windows 桌面端 | CMake 3.21+、C++17、Windows SDK、MSVC 和 ATL 头文件及库 | Visual Studio 2022、MSVC 14.44、Windows SDK 10.0.26100.0 |
| Web 前端 | Node.js 20.19+ 的 20.x 或 Node.js 22.12+、npm | Node.js 24.21、npm 11.19 |
| Go 中转 | Go 1.26+ | Go 1.27.4 |

Visual Studio 安装器中选择「使用 C++ 的桌面开发」，并安装适用工具集的 C++ ATL 组件。Windows 端用系统 Win32、GDI+、COM、Winsock、Schannel、Crypt32 和 DPAPI，ATL 用于承载 RDP Viewer ActiveX 控件。

UI 布局和按钮由 Win32/GDI+ 实现。显示远端桌面依赖系统 Windows Desktop Sharing 组件，编译链接成功后仍需在目标系统实测组件可用性。

Go 使用 `modernc.org/sqlite` 及其间接依赖。前端使用 Vue、Vite 和 Vue 插件，当前源码使用原生 HTML 控件及 CSS。构建会下载相应依赖。

## Windows 桌面端

在 PowerShell 中分别构建 x64 和 x86。

```powershell
cmake -S desktop -B desktop/build/x64 -G "Visual Studio 17 2022" -A x64
cmake --build desktop/build/x64 --config Release

cmake -S desktop -B desktop/build/x86 -G "Visual Studio 17 2022" -A Win32
cmake --build desktop/build/x86 --config Release
```

每个架构会生成两个程序。

| 产物 | 用途 |
| --- | --- |
| `desktop/build/x64/Release/RemoteDesk.exe` | 64 位主控端 |
| `desktop/build/x64/Release/RemoteDeskHost.exe` | 64 位被控端 |
| `desktop/build/x86/Release/RemoteDesk.exe` | 32 位主控端 |
| `desktop/build/x86/Release/RemoteDeskHost.exe` | 32 位被控端 |

程序使用静态 MSVC 运行库，目标宏设为 Windows 7，子系统版本为 6.01。Windows 7 64 位上的被控端及 Windows 11 上的主控端已有实测记录，32 位操作系统及其他系统版本的覆盖情况见测试文档。

## Web 前端

在 `relay/web` 目录中执行。

```powershell
npm.cmd ci
npm.cmd run build
```

Linux 或 macOS 构建主机可使用 `npm ci` 和 `npm run build`。输出目录为 `relay/web/dist`。

Go 的 `//go:embed web/dist` 会将构建结果嵌入程序。首次 Go 构建、Go 测试和修改前端后的重新发布，都要先生成这个目录。前端源代码及锁文件入库，`dist` 和 `node_modules` 由 Git 忽略。

`npm run dev` 可用于本地样式开发。当前 Vite 配置只启用 Vue 插件，管理 API 使用同源 `/api/admin/` 路径。完整登录联调通过 Go 提供的 HTTPS 页面进行。

## Go 服务

先完成上一步前端构建，再在 `relay` 目录中执行。

```powershell
go mod download
go test ./...
go vet ./...
go build -trimpath -o build/relay.exe .
```

在 Windows 上为 Linux x86_64 主机交叉编译。

```powershell
$env:GOOS = "linux"
$env:GOARCH = "amd64"
$env:CGO_ENABLED = "0"
go build -trimpath -o build/relay-linux-amd64 .
```

交叉编译在当前 PowerShell 进程中设置环境变量，后续编译其他目标时相应调整。

Linux 构建主机在 `relay` 目录中执行。

```sh
CGO_ENABLED=0 go build -trimpath -o build/relay .
```

## 发布文件

桌面两端按角色、架构分别分发相应可执行文件。中转发布 Go 可执行文件、按示例填写的配置文件、TLS 证书及私钥。SQLite 文件在运行时创建，目录需预先存在并对服务进程可写。

公测版可在同一 x64 构建目录生成。默认选中「阿里云武汉」，使用 `8.148.72.117:18000`、内置证书指纹和公测专用 API Key，三项均为只读。选择「自定义服务器」可填写自己的地址、证书指纹和 API Key。公测 Key 写入构建目录内的 `public-beta-credentials.h`，该目录由 Git 忽略。签发公测包时使用单独的可撤销 Key。

```powershell
$betaKey = Read-Host '公测 API Key' -MaskInput
if ($betaKey -cnotmatch '^rd_[A-Za-z0-9_-]{43}$') { throw '公测 API Key 格式有误' }
'#define REMOTE_DESK_PUBLIC_BETA_API_KEY L"{0}"' -f $betaKey |
    Set-Content desktop/build/x64/public-beta-credentials.h -Encoding ascii
Remove-Variable betaKey
cmake --build desktop/build/x64 --config Release --target RemoteDeskPublicBeta RemoteDeskHostPublicBeta
$release = 'desktop/build/x64/Release'
Compress-Archive -LiteralPath "$release/RemoteDesk-主控端-公测.exe", "$release/RemoteDesk-被控端-公测.exe" `
    -DestinationPath "$release/RemoteDesk-x64-公测.zip" -Force
```

中转运行时直接提供嵌入的前端页面，页面更新需要重新构建前端并重新编译 Go 程序。数据库、私钥和部署配置放在运行目录中管理。

`desktop/build`、`relay/build` 中的本机工具链、临时联调脚本和试用凭据均由 Git 忽略。全新检出按本文命令构建即可。
