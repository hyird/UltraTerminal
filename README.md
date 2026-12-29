# Ultraterimal

[![CI](https://github.com/hyird/UltraTerminal/actions/workflows/ci.yml/badge.svg)](https://github.com/hyird/UltraTerminal/actions/workflows/ci.yml)

浏览器远程桌面与终端访问平台。Agent、共享协议和网关使用 C++20（基于 [Ruvia](https://github.com/hyird/Ruvia)），数据库为 MariaDB，前端使用 React + TypeScript + Tailwind CSS + HeroUI Pro（Bun 构建）。

- **Windows Agent**：LocalSystem 系统服务 + 目标会话高权限桌面工作进程，DXGI Desktop Duplication 整帧采集，Media Foundation 硬件编码优先、内嵌 OpenH264 软件回退，独立光标传输，支持未登录、锁屏与 UAC 桌面切换，内嵌 Credential Provider 自动登录，同时提供交互式 ConPTY 终端与文件传输。通过原生加密 QUIC/UDP（降级 TLS/TCP）主动连接网关。
- **Linux x64 Agent**：全静态 musl 单文件部署（`systemd` 系统服务），内嵌交互式 PTY 终端（`@xterm/xterm`）与跨平台文件传输（支持目录流式 ZIP64 下载），支持一键脚本安装、在线自更新与系统重启；不包含 Linux 图形桌面采集或监控探针。
- **网关（Server）**：基于 `ruvia::web` 提供 HTTP/WS 与管理 API（外部反向代理终止 HTTPS/WSS），独立端口提供 Agent 原生 UDP/TCP 入口，全核同构事件循环，MariaDB 持久化用户、设备、授权与审计。
- **前端（Web）**：工作台（概览、我的设备、连接申请弹窗）与管理员控制台（设备清单、设备授权、用户管理、平台设置）分离，支持 TOTP 双因素认证与 Telegram 连接确认，通过 `/api/events` WSS 实时推送状态。

开发规范与目录契约见 [AGENTS.md](AGENTS.md)。

## 构建与测试

依赖通过 vcpkg manifest 管理（不固定 `builtin-baseline`，使用最新 `vcpkg` 依赖）；[Ruvia 2.0.0](https://github.com/hyird/Ruvia/releases/tag/v2.0.0) 在 [CMakeLists.txt](CMakeLists.txt) 中通过 FetchContent 固定正式标签对应的提交 SHA。

Windows 和 Linux Agent 共用 [agent/config/version.txt](agent/config/version.txt) 中的三段版本号。发布时只修改此文件；程序上报、`--version`、Windows 文件属性、MSI 和更新清单使用同一版本，驱动 `DriverVer` 按 Windows 格式补 `.0`。在线更新只接受更高版本。

### Windows Agent

需要 MSVC、Windows SDK、CMake 3.28+ 并设置 `VCPKG_ROOT`（静态链接 `/MT` 与 `x64-windows-static`）。构建虚拟显示驱动还需要匹配的 WDK。CI 使用 Visual Studio 2026 和微软 NuGet 的 Windows SDK、SDK x64 库及 WDK `10.0.28000.3231`，不依赖镜像内置的旧版头文件和库。

```powershell
cmake -S . -B build/windows-agent -A x64 `
  "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows-static -DVCPKG_HOST_TRIPLET=x64-windows-static `
  "-DVCPKG_INSTALLED_DIR=$PWD/build/vcpkg_installed" `
  -DULTRATERIMAL_BUILD_AGENT=ON -DULTRATERIMAL_BUILD_SERVER=OFF -DBUILD_TESTING=ON
cmake --build build/windows-agent --config Release
ctest --test-dir build/windows-agent -C Release -L unit --output-on-failure
```

输出文件：`build/windows-agent/agent/Release/` 下的 `agent.exe`、`ultraterimal_login.dll` 和用于 MSI 安装向导的 `ultraterimal_installer.dll`（嵌入安装包，不单独分发）。

打包 MSI（CI 使用 .NET SDK 11.0.x，自动安装 WiX 7.0.1，要求工作区无未提交改动）：

```powershell
./agent/platform/windows/package_agent.ps1 `
  -AgentExe build/windows-agent/agent/Release/agent.exe `
  -LoginDll build/windows-agent/agent/Release/ultraterimal_login.dll `
  -InstallerDll build/windows-agent/agent/Release/ultraterimal_installer.dll `
  -CaBundle path/to/ca.pem `
  -DependencyRoot build/vcpkg_installed/x64-windows-static `
  -RuviaRoot build/windows-agent/_deps/ruvia-src `
  -Output build/deployment/ultraterimal-agent.msi `
  -GatewayHost <证书域名> -GatewayAddress <源站地址>
```

### Linux Server

使用 `clang-cross`（`x86_64-unknown-linux-musl`）、CMake、Ninja 和 vcpkg 构建全静态二进制：

```sh
cmake -S . -B build/linux-server -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_TARGET_TRIPLET=x64-linux-musl -DVCPKG_HOST_TRIPLET=x64-linux-musl \
  -DVCPKG_OVERLAY_TRIPLETS="$PWD/cmake/triplets" \
  -DVCPKG_CHAINLOAD_TOOLCHAIN_FILE="$PWD/cmake/llvm.cmake" \
  -DULTRATERIMAL_BUILD_AGENT=OFF -DULTRATERIMAL_BUILD_SERVER=ON \
  -DVCPKG_MANIFEST_FEATURES=server -DBUILD_TESTING=ON
cmake --build build/linux-server --parallel
ctest --test-dir build/linux-server -L unit --output-on-failure
```

输出文件：`build/linux-server/server/gateway`。Windows 下如需构建服务端，添加 `-DULTRATERIMAL_BUILD_SERVER=ON -DVCPKG_MANIFEST_FEATURES=server`。

### Linux x64 Agent

使用与网关相同的 `clang-cross`（`x86_64-unknown-linux-musl`）工具链构建全静态二进制（仅包含 SSH/PTY 终端、跨平台文件传输、更新与系统重启）：

```sh
cmake -S . -B build/linux-agent -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_TARGET_TRIPLET=x64-linux-musl -DVCPKG_HOST_TRIPLET=x64-linux-musl \
  -DVCPKG_OVERLAY_TRIPLETS="$PWD/cmake/triplets" \
  -DVCPKG_CHAINLOAD_TOOLCHAIN_FILE="$PWD/cmake/llvm.cmake" \
  -DULTRATERIMAL_BUILD_AGENT=ON -DULTRATERIMAL_BUILD_SERVER=OFF -DBUILD_TESTING=ON
cmake --build build/linux-agent --parallel
ctest --test-dir build/linux-agent -L unit --output-on-failure
```

输出文件：`build/linux-agent/agent/agent`。

### 前端

使用 [web/package.json](web/package.json) 指定的 Bun 1.5.0（HeroUI Pro 需先 `bun x heroui-pro login`，CI 通过 `HEROUI_AUTH_TOKEN` 注入）：

```powershell
cd web
bun install --frozen-lockfile
bun run format:check
bun run test
bun run build
```

构建从 `protocol/schemas/` 下按领域划分的消息定义生成客户端契约，`session.proto` 是信封入口。输出 `build/web/index.html`（CSS 内嵌）与 `web-assets/` 下的登录入口及业务包。本地托管 JetBrainsMono Nerd Font Mono 与 Maple Mono NF CN 字体（OFL 许可位于 `web/public/fonts/`）。

## 网关配置与运行

升级前备份 MariaDB，停止旧网关，执行 `gateway --migrate`，再发布同一版本的网关、前端和 Agent。目录协议和列表响应不兼容旧客户端，旧页面需刷新。网关失去独占租约或无法按时确认续租时停止服务。

- `/api/users`、`/api/tokens`、`/api/approvals` 返回 `items`，`/api/devices` 和 MCP `devices_list` 返回 `devices`。首请求不传 `after`；若响应包含 `next_cursor`，将其原样作为下次请求的 `after`，直至不再返回游标。每页只包含当前有权查看的数据。浏览器收到完整设备或申请快照后才替换对应列表。
- `/api/devices/files/list` 和 MCP `file_list` 同样使用 `after` 和 `next_cursor`，翻页时保持设备和目录不变。目录优先，按名称排序；目录变化后刷新可从头读取。MCP `file_read` 支持从任意行开始，单次最多返回 256 KiB 文本；有后续内容时将 `next_offset_bytes` 作为下一次的 `offset_bytes`，不再同时传 `offset_line`。
- 账户、令牌、设备、注册码、终端、状态订阅与文件传输不按固定总数拒绝；独占桌面、认证限流、消息和归档安全限制仍生效。普通文件分块传输，同设备集中建连时按序排队，配对后立即让出握手名额。Web 与 MCP 在配对或首帧超时后可在原时限内换新传输 ID 重建一次；明确拒绝、取消或已开始传输的数据不自动重试。队列或设备资源繁忙返回 HTTP 429，专用连接建立失败返回 HTTP 502。反向代理也应配置合适的上传大小、流式转发与超时策略。
- Agent 更新请求返回操作 ID；重复请求同一发布包不会并发安装。安装结果在重连后重发，网关只在目标版本以原设备身份连接并报告成功后确认升级，不以诊断日志判断成功。超过 15 分钟未收到结果的操作记为未知，迟到结果只更新原操作。

配置文件为 JSON，相对路径按配置文件所在目录解析，含数据库凭据的配置须限制为服务账户与管理员可读：

| 字段 | 含义 |
| --- | --- |
| `address`、`port` | 反向代理上游 HTTP/WS 监听地址与端口（默认 `127.0.0.1`、`8080`） |
| `workers` | Web 和原生入口各自的 Worker 数，默认逻辑 CPU 数的一半（向下取整、至少 1），可在 1 到逻辑 CPU 数之间设置。每个 Web Worker 使用 1 条 MariaDB 连接，另为租约和维护各预留 1 条。 |
| `trusted_proxies` | 允许提供转发地址与协议的反向代理 CIDR 列表；只填写受控代理的地址。 |
| `native_address`、`native_port` | Agent 原生 UDP/TCP 监听地址与端口（默认 `0.0.0.0`、`7443`） |
| `native_host`、`native_public_address` | Agent TLS 校验域名与直连源站地址（CDN 场景必填源站地址） |
| `native_certificate_file`、`native_key_file` | 原生入口证书链与私钥（必填） |
| `database` | MariaDB 配置：`host`、`port`、`username`、`password`、`database`；可选 `socket`、`tls_ca` |
| `security_key_file` | 64 位小写十六进制随机密钥文件，用于加密 TOTP 与 Bot 凭据（Linux 权限 `0600`） |
| `origin` | 浏览器外部 HTTPS 来源（不含路径） |
| `web_root` | 前端静态资源目录（部署时保留已发布的 `windows-agent.json`、`linux-agent.json` 与 `assets/`） |

运行命令：

```sh
gateway --migrate <config.json>    # 执行版本化 MariaDB 迁移
gateway --bootstrap <config.json>  # 从 stdin 读取 {"username","password"} 创建首个管理员
gateway --reset-password admin     # 使用 /etc/ultraterimal/gateway.json
gateway --reset-password <username> <config.json>  # 指定其他配置文件
gateway --serve <config.json>      # 启动 Web 与原生入口
```

仅限 Linux 服务器本机 root 执行密码重置，目标必须是未停用的管理员。无需输入原密码、TOTP 或恢复码。命令拒绝重定向标准输出。重置会清除登录失败计数和冷却时间。

网关生成 24 位随机密码，从大小写英文字母和数字中仅排除 `iIl1o0O`。事务提交后仅在终端显示一次，请立即保存到密码管理器。重置保留角色和双重验证，撤销全部登录会话与 API 令牌，并记录审计事件。无需重启网关。

Nginx 反向代理上游示例（WebSocket 回源固定 HTTP/1.1 Upgrade）。仅上传路由关闭请求缓冲和 Nginx 默认大小限制；其他请求保留缓冲和大小限制。网关按请求体连续 45 秒无进展超时，不对持续上传设置总时长上限。

```nginx
location / {
    proxy_pass http://127.0.0.1:8080;
    proxy_http_version 1.1;
    proxy_set_header Host $host;
    proxy_set_header Upgrade $http_upgrade;
    proxy_set_header Connection "upgrade";
    proxy_set_header X-Forwarded-Proto https;
    proxy_set_header X-Forwarded-For $remote_addr;
    proxy_buffering off;
    proxy_read_timeout 75s;
    proxy_send_timeout 75s;

    location = /api/devices/files/upload {
        client_max_body_size 0;
        client_body_timeout 45s;
        proxy_request_buffering off;
        proxy_pass http://127.0.0.1:8080;
    }
}
```

远控诊断与断线日志写入网关服务日志，可按 `session_id` 查询 `journalctl -u ultraterimal`。

## Agent 安装与运维

在控制台“我的设备”中添加设备（选择 `Windows x64` 或 `Linux x64`）并生成一次性安装命令：
- **Windows x64**：双击 MSI 使用图形向导，或以管理员身份在 PowerShell 中执行控制台提供的一键安装命令。两种方式都会注册设备并启动 `UltraterimalAgent` 服务。
- **Linux x64**：以 root 或 `sudo` 执行 `curl -fsSL '.../api/install.sh?...' | sudo sh`，下载静态二进制到 `/opt/ultraterimal/agent` 并注册启动 `ultraterimal-agent.service`。

### Windows 图形安装向导

1. 从管理员提供的发布包或对应提交的 `windows-installer-<提交 SHA>` 构件中取得 MSI，核对其 SHA-256 与可信发布清单 `windows-agent.json` 一致，双击安装包。
2. 确认远程访问权限并选择“下一步”。核对预填的网关证书域名、直连地址和端口（默认 `7443`）。域名不要带 `https://`；直连地址留空时使用证书域名连接。
3. 首次安装时将“我的设备”中待注册设备的整条 Windows 安装命令粘贴到“注册码”，也可以只填 `code=` 后的 64 位一次性注册码。向导只提取注册码，不执行命令。请勿分享注册码或安装命令。
4. 选择“安装”，按 Windows 提示授权。完成后在控制台确认设备在线。已有设备升级、重装会保留原身份和网关配置，不需要新注册码。

注册失败时检查网关、证书、端口和注册码有效性后重试。提示身份不完整时请先检查本机配置和凭据，不要删除后重新绑定。`msiexec /qn` 不显示向导，不代替一键安装命令中的注册步骤。

### 在线更新与运行诊断

在线更新由 Agent 服务通过原生加密连接下载并校验发布包，独立安装进程只复验本地文件，不读取或备份设备凭据。Windows 安装后恢复服务自动启动及服务 SID；Linux 需要 `systemd-run` 和 `systemctl`，独立更新单元重启服务并核对实际运行的程序，切换失败时回滚并尝试恢复原服务。

服务读取同目录 `agent.json`（字段：`host`、`address`、`port`、`device_id`、`ca_file`、`credential_file`；Linux 支持 `"ca_file": "system"` 使用系统根证书）。常用 CLI：

| 命令 | 用途 |
| --- | --- |
| `agent --probe` | 检查本机采集/终端与编码能力 |
| `agent --connection-check <config.json>` | 验证原生鉴权、握手与心跳 |
| `agent --connect <config.json>` | 前台维持连接（Ctrl+C 停止） |
| `agent --status` / `--start` / `--stop` / `--uninstall` | 服务状态查询、启停与卸载 |
| `agent.exe --install-login-provider` / `--remove-login-provider` | 注册或注销 Windows 登录组件（仅 Windows） |

桌面工作进程异常写入 Windows `Application` 事件日志（来源 `UltraterimalDesktop`，事件 ID `1001`）。

Windows Server 2016（桌面体验）的远程桌面需要支持 DXGI Desktop Duplication 的显示输出；交互终端在无 ConPTY 的旧版系统（如 Server 2016）上通过随附的 WinPTY 运行，附带的虚拟显示驱动要求 Server 2022 或更新版本。

Windows Agent 保留已安装的虚拟显示适配器，但空闲时不连接虚拟显示器。有活动硬件显示器时，远控直接使用原显示器；无屏或仅有软件、虚拟显卡时，按需接入虚拟屏。截图和桌面操作优先使用现有显示，缺少输出时才临时接入。最后一个使用方退出后虚拟屏断开，无需卸载驱动。

## 持续集成

GitHub Actions（[.github/workflows/ci.yml](.github/workflows/ci.yml)）在 `main` 推送、PR 与手动触发时运行：

- Linux 使用 `ubuntu-latest`（当前为 Ubuntu 26.04）；每次运行解析最新 `clang-cross`（校验 SHA256）与 `microsoft/vcpkg` `master` 提交。mise 安装稳定版 CMake、Ninja、ccache 和 clang-format；当前构建工具版本分别为 4.5.2、1.13.2、4.14.4 和 23.1.7。
- 并行执行前端单测与构建、Linux Server 全静态构建与 `unit` 单测、Linux Agent 全静态构建与 `unit` 单测、Windows Agent 静态构建、`unit` 单测与 MSI 打包。网关和前端均通过后，组装同一提交的 Server 发布包。
- 仅运行功能单元测试，不自动部署；真实 DXGI、锁屏/UAC 与端到端验收在专用测试环境执行。

## 许可

Windows Agent 及其本项目对应源代码按 GPL-3.0-or-later 发布，详见 [agent/LICENSE.md](agent/LICENSE.md) 与 [agent/COPYING](agent/COPYING)。
