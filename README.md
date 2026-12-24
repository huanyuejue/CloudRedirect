<p align="center">
  <a href="README.zh-CN.md">
    <img src="https://flagcdn.com/w40/cn.png" width="22" alt="China flag">
    简体中文
  </a>
  &nbsp;|&nbsp;
  <a href="README.md">
    <img src="https://flagcdn.com/w40/us.png" width="22" alt="United States flag">
    <b>English</b>
  </a>
</p>

> **Maintenance Notice**: The original author has deleted the upstream repository (`Selectively11/CloudRedirect`). This repository was initially kept as a personal archive of the upstream code, and is now independently maintained by me based on that archive—continuously adapting to Windows version Steam updates, fixing issues, and iterating on features. The main branch no longer remains identical to the original upstream.

# CloudRedirect

CloudRedirect is a cloud-save redirection tool for games added to Steam through third-party library tools. It intercepts those games' Steam Cloud requests and redirects them to the configured storage provider (Google Drive, OneDrive, R2, S3, WebDAV, a local folder, or Steam 760 Cloud). It applies only to games added through such tools; games the signed-in account natively owns keep using Steam Cloud normally and are not affected.

## Supported cloud providers

- **Google Drive**
- **OneDrive**
- **Cloudflare R2**
- **S3-Compatible** - AWS S3, MinIO, Backblaze B2, Wasabi, DigitalOcean Spaces, and any self-hosted S3 server.
- **Local folder / mapped drive** - by request of literally one user.
- **WebDAV** - Generic WebDAV servers (Nextcloud/ownCloud, Alist/OpenList, Nutstore, Synology, IIS, Apache mod_dav, etc.) with Basic, Digest, NTLM, Negotiate and Bearer authentication, anonymous access and self-signed certificates.
- **Steam 760 Cloud** - Writes cloud saves for games added through third-party tools to the signed-in Steam account's AppID 760 cloud storage, stored per game under `fsl/<appId>/`. Requires no third-party account; Steam must be running and signed in. Shares the AppID 760 quota with screenshots. Configure `"provider": "steam760"` and an absolute `steam_path` in `config.json`.

With more to come over time.

### WebDAV

Generic WebDAV support, with no server-specific adaptation. Authentication covers Basic, Digest, NTLM, Negotiate, Bearer and anonymous access; transport covers HTTPS, self-signed certificates, LAN HTTP, custom ports and the system proxy.

This repository only maintains the Windows DLL. The WebDAV configuration entry is written to `%APPDATA%\CloudRedirect\` by the host's (Fluent-Steam-Lua) cloud save page:

- `config.json`: `"provider": "webdav"`. `token_path` points to the credentials file (falls back to `webdav_credentials.json` when empty).
- `webdav_credentials.json` example:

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

Field descriptions:

- `url`: Full URL of the target collection (the WebDAV server or user directory). The tool creates a `CloudRedirect` directory under it, or uses the URL directly if it already ends with `/CloudRedirect`.
- `auth`: `basic` (default, sent upfront), `auto` (negotiates after a 401 response, automatically selecting Digest/NTLM/Negotiate), `digest`, `ntlm`, `negotiate`, `bearer` (with `bearer_token`), `none` (anonymous).
- `key_prefix`: Optional subdirectory under the base. Spaces and Chinese characters are URL-encoded automatically.
- `allow_insecure_tls`: Skip certificate verification (self-signed servers). An explicit `http://` URL is treated as allowing plaintext and logs a warning; `allow_insecure_http` is kept only for consistency with other providers' configuration fields.
- `timeout_sec`: Per-request timeout in seconds; 0 uses the transport default (maximum 300).
- `extra_headers`: Additional request headers, for example `Translate: f` for IIS.

The credentials file may be plaintext JSON; the DLL encrypts and rewrites it with DPAPI on first read. Restart Steam after changing the configuration. Some servers (such as IIS) require you to enable WebDAV publishing and adjust request body size limits yourself.

### Steam 760 Cloud

Writes cloud saves for games added through third-party tools to the signed-in Steam account's AppID 760 cloud storage, with no external storage account. The DLL uses the Steam client's UnifiedMessages session directly; Steam must be running and signed in. When Steam is not running, the CLI returns `steam_pipe_unavailable`.

- `config.json`: `"provider": "steam760"`, plus the absolute path of the Steam installation as `"steam_path"` (written when the FSL host switches to this provider).
- Game files are stored under `fsl/<appId>/<relative path>`; CloudRedirect's own metadata stays under `cr/<accountId>/...`. Both live in AppID 760 cloud storage.
- Quota is shared with other AppID 760 data (such as Steam screenshots). The DLL reads `existing_bytes` / `existing_files` / `max_num_bytes` / `max_num_files` from `Cloud.ClientGetAppQuotaUsage#1`; the limits returned by the server apply.

CLI (`cloud_redirect_cli.exe`, or a host that loads the DLL with `--cli`):

```
cloud_redirect_cli.exe provider-info steam760
cloud_redirect_cli.exe provider-quota steam760 <init.json>
cloud_redirect_cli.exe provider-files steam760 <init.json> <request.json>
```

`init.json` must contain at least `{"steam_path":"..."}`. `provider-files` uses `request.json` with `{"operation":"list","path":""}`, `read` / `write` with `payload_path`, and `delete` with a logical file path. The returned JSON fields `success`, `entries[{path,size,modified_time}]`, `used_bytes`, `max_bytes`, etc. are consumed by the FSL host.

## Usage (Windows)

CloudRedirect is the native core DLL used by [Fluent-Steam-Lua](https://github.com/huanyuejue/Fluent-Steam-Lua) for cloud-save redirection. It has no standalone GUI; release artifacts contain only `cloud_redirect.dll` and `cloud_redirect.dll.sha256`.

In Fluent-Steam-Lua, open the Cloud Save page, choose a storage provider, and enable cloud-save redirection. The host deploys the bundled CloudRedirect DLL and writes the configuration. Restart Steam when prompted for the change to take effect.

The latest DLL release is available on the [Releases page](https://github.com/huanyuejue/CloudRedirect/releases).

## Building from source (Windows)

### Prerequisites

- Visual Studio 2022 or Build Tools with the C++ workload
- CMake 3.20+ (the release workflow uses Ninja Multi-Config)

### Build

```powershell
cmake -S . -B build -G "Ninja Multi-Config"
cmake --build build --config Release --target cloud_redirect
```

The output is `build/Release/cloud_redirect.dll`. This is the only target used for releases and by Fluent-Steam-Lua; no .NET SDK, WPF workload, standalone GUI or installer is required.

If you prefer the Visual Studio generator, replace the configure command with `cmake -S . -B build -G "Visual Studio 17 2022" -A x64`.

## Third-Party Notices

### LoyDgIk/CloudRedirect — Steam 760 cloud redirection

The Steam 760 cloud redirection implementation in this repository is a modified implementation based on the Steam 760 redirection implementation from [`LoyDgIk/CloudRedirect`](https://gitee.com/LoyDgIk/CloudRedirect) on Gitee, which is also distributed under the MIT License. The upstream copyright and license notices are in this repository's [`LICENSE`](LICENSE); see [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md) for the third-party notice.