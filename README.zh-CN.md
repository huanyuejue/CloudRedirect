<p align="center">
  <a href="README.zh-CN.md">
    <img src="https://flagcdn.com/w40/cn.png" width="22" alt="China flag">
    <b>简体中文</b>
  </a>
  &nbsp;|&nbsp;
  <a href="README.md">
    <img src="https://flagcdn.com/w40/us.png" width="22" alt="United States flag">
    English
  </a>
</p>

> **维护声明**：原作者已删除上游仓库（`Selectively11/CloudRedirect`）。本仓库最初作为个人留档保存了上游代码，现由本人基于该存档**自行二次维护**——持续适配 Windows 版本 Steam 更新、修复问题并迭代功能，主分支不再保持上游原样。

# CloudRedirect

CloudRedirect 是一个面向通过第三方入库工具添加到 Steam 的游戏的云存档重定向工具。它会拦截这些游戏的 Steam Cloud 请求，并将其重定向到配置的存储服务（Google Drive、OneDrive、R2、S3、WebDAV、本地文件夹或 Steam 760 云端）。该功能只作用于通过入库工具添加的游戏；当前登录账号原生拥有许可的游戏仍使用 Steam 官方云存档，不受影响。

## 支持的云存储服务

- **Google Drive**
- **OneDrive**
- **Cloudflare R2**
- **S3 兼容** - AWS S3、MinIO、Backblaze B2、Wasabi、DigitalOcean Spaces，以及任意自建 S3 服务。
- **本地文件夹 / 映射磁盘** - 应一位用户的要求加入。
- **WebDAV** - 通用 WebDAV 服务端（Nextcloud/ownCloud、Alist/OpenList、坚果云、群晖、IIS、Apache mod_dav 等），支持 Basic、Digest、NTLM、Negotiate、Bearer、匿名认证与自签证书。
- **Steam 760 云端** - 把入库游戏的云存档写到当前登录账号的 Steam AppID 760 云存储，按 `fsl/<appId>/` 分游戏存放。无需第三方账号，要求 Steam 运行且已登录；与截图共用 760 配额。配置 `"provider": "steam760"`，并在 `config.json` 写绝对路径 `steam_path`。

后续会支持更多服务。

### WebDAV

通用 WebDAV 支持，不做特定服务端适配；认证覆盖 Basic、Digest、NTLM、Negotiate、Bearer、匿名，传输覆盖 HTTPS、自签证书、内网 HTTP、自定义端口与系统代理。

本仓库只维护 Windows DLL，WebDAV 的配置入口由宿主（Fluent-Steam-Lua）的云存档页写入 `%APPDATA%\CloudRedirect\`：

- `config.json`：`"provider": "webdav"`，`token_path` 指向凭据文件（留空时回退到 `webdav_credentials.json`）。
- `webdav_credentials.json` 示例：

```json
{
  "url": "https://dav.example.com/remote.php/dav/files/user/",
  "username": "user",
  "password": "app-password",
  "auth": "basic",
  "key_prefix": "",
  "allow_insecure_http": false,
  "allow_insecure_tls": false,
  "timeout_sec": 0,
  "extra_headers": []
}
```

字段说明：

- `url`：目标集合的完整地址（WebDAV 服务器或用户目录）；工具会自动在其下创建 `CloudRedirect` 目录，若 URL 已以 `/CloudRedirect` 结尾则直接使用。
- `auth`：`basic`（默认，预发送）、`auto`（401 协商，自动选择 Digest/NTLM/Negotiate）、`digest`、`ntlm`、`negotiate`、`bearer`（配合 `bearer_token`）、`none`（匿名）。
- `key_prefix`：base 下的可选子目录，含空格/中文会自动编码。
- `allow_insecure_tls`：跳过证书校验（自签服务端）。URL 显式写成 `http://` 时即视为允许明文并记录警告；`allow_insecure_http` 仅为与其它 provider 的配置字段保持一致而保留。
- `timeout_sec`：单请求超时秒数，0 表示传输层默认值（最大 300）。
- `extra_headers`：附加请求头，例如 IIS 的 `Translate: f`。

凭据文件可直接写明文 JSON，DLL 首次读取时会用 DPAPI 加密回写；修改配置后需重启 Steam。部分服务端（如 IIS）需要自行启用 WebDAV 发布并调整请求体大小限制。

### Steam 760 云端

将入库游戏的云存档写入当前登录 Steam 账号的 AppID 760 云存储，不依赖外部存储账号。DLL 直接使用 Steam 客户端的 UnifiedMessages 会话，要求 Steam 正在运行且已登录；Steam 未运行时 CLI 会返回 `steam_pipe_unavailable`。

- `config.json`：`"provider": "steam760"`，以及 Steam 安装目录的绝对路径 `"steam_path"`（宿主 FSL 切到该 provider 时写入）。
- 游戏文件放在 `fsl/<appId>/<相对路径>`；CloudRedirect 自身的元数据仍放在 `cr/<accountId>/...`，两者都在 AppID 760 的云存储内。
- 配额与 AppID 760 的其它数据（Steam 截图等）共用，读取 `Cloud.ClientGetAppQuotaUsage#1` 返回的 `existing_bytes` / `existing_files` / `max_num_bytes` / `max_num_files`；上限以服务端返回值为准。

CLI（`cloud_redirect_cli.exe`，或以 `--cli` 加载 DLL 的宿主）：

```
cloud_redirect_cli.exe provider-info steam760
cloud_redirect_cli.exe provider-quota steam760 <init.json>
cloud_redirect_cli.exe provider-files steam760 <init.json> <request.json>
```

`init.json` 至少包含 `{"steam_path":"..."}`；`provider-files` 的 `request.json` 使用 `{"operation":"list","path":""}`、`read` / `write` 配合 `payload_path`、`delete` 配合文件逻辑路径。返回 JSON 的 `success`、`entries[{path,size,modified_time}]`、`used_bytes`、`max_bytes` 等字段由宿主 FSL 消费。

## 使用（Windows）

CloudRedirect 是 [Fluent-Steam-Lua](https://github.com/huanyuejue/Fluent-Steam-Lua) 用于云存档重定向的原生核心 DLL，不提供独立 GUI；发布产物只有 `cloud_redirect.dll` 和 `cloud_redirect.dll.sha256`。

在 Fluent-Steam-Lua 中打开「云存档」页面，选择存储服务并启用云存档重定向。宿主会部署内置的 CloudRedirect DLL 并写入配置，按提示重启 Steam 后生效。

最新 DLL 版本见 [Releases 页面](https://github.com/huanyuejue/CloudRedirect/releases)。

## 从源码构建（Windows）

### 前置要求

- Visual Studio 2022 或 Build Tools，包含 C++ 工作负载
- CMake 3.20+（发布工作流使用 Ninja Multi-Config）

### 构建

```powershell
cmake -S . -B build -G "Ninja Multi-Config"
cmake --build build --config Release --target cloud_redirect
```

产物为 `build/Release/cloud_redirect.dll`。这是发布和 Fluent-Steam-Lua 唯一使用的构建目标，不需要 .NET SDK、WPF 工作负载、独立 GUI 或安装器。

如果更习惯 Visual Studio 生成器，把配置命令换成 `cmake -S . -B build -G "Visual Studio 17 2022" -A x64` 即可。

## 第三方声明

### LoyDgIk/CloudRedirect — Steam 760 云端重定向

本仓库的 Steam 760 云端重定向实现，基于 Gitee 上 [`LoyDgIk/CloudRedirect`](https://gitee.com/LoyDgIk/CloudRedirect) 的 Steam 760 重定向实现修改而来；该项目同样使用 MIT 协议，原项目版权与许可声明见本仓库 [`LICENSE`](LICENSE)，第三方声明见 [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md)。