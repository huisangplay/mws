#!/usr/bin/env pwsh
# ===========================================================================
# tools/publish_release.ps1 —— 发布 GitHub Release
#
# 流程：
#   1. 打包发布产物（mws.hpp + libmws.a + README + 许可证）
#   2. 创建 zip
#   3. 打 tag（如果还没打）
#   4. 推 tag
#   5. 创建 GitHub Release，上传 zip 作为附件
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File tools/publish_release.ps1 `
#       -Version v0.1.0 -Draft
# ===========================================================================
param(
    [string]$Version = 'v0.1.0',
    [string]$Title = '',
    [string]$Notes = '',
    [switch]$Draft,
    [switch]$SkipBuild
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

if (-not $Title) { $Title = "mws $Version" }

Write-Host ''
Write-Host '=========================================================' -ForegroundColor Cyan
Write-Host " 发布 $Version" -ForegroundColor Cyan
Write-Host '=========================================================' -ForegroundColor Cyan
Write-Host ''

# ---- 凭据 ----
function Get-GitHubToken {
    $gitExe = 'git'
    $desktopGit = "$env:LOCALAPPDATA\GitHubDesktop\app-3.6.7\resources\app\git\cmd\git.exe"
    if (Test-Path $desktopGit) { $gitExe = $desktopGit }
    $inFile = Join-Path $env:TEMP ("cred_" + [guid]::NewGuid().ToString('N') + ".txt")
    [System.IO.File]::WriteAllText($inFile, "protocol=https`nhost=github.com`n`n",
                                   (New-Object System.Text.UTF8Encoding($false)))
    try {
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = 'cmd.exe'
        $psi.Arguments = "/c `"type `"`"$inFile`"`" | `"$gitExe`" credential fill`""
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError  = $true
        $psi.UseShellExecute = $false
        $psi.CreateNoWindow = $true
        $p = [System.Diagnostics.Process]::Start($psi)
        $out = $p.StandardOutput.ReadToEnd()
        $p.WaitForExit()
        if ($out -match '(?m)^password=(.+)$') { return $Matches[1].Trim() }
    } catch {
    } finally {
        Remove-Item $inFile -Force -ErrorAction SilentlyContinue
    }
    return $null
}

$token = Get-GitHubToken
if (-not $token) { Write-Host '❌ 拿不到凭据' -ForegroundColor Red; exit 1 }

$headers = @{
    'Authorization' = "Bearer $token"
    'User-Agent'    = 'mws-release-script'
    'Accept'        = 'application/vnd.github+json'
    'X-GitHub-Api-Version' = '2022-11-28'
}

$me = Invoke-RestMethod -Uri 'https://api.github.com/user' -Headers $headers -TimeoutSec 20
$owner = $me.login
$repo  = 'mws'
Write-Host "仓库: $owner/$repo" -ForegroundColor Green

# ---- 1. 构建发布产物 ----
$releaseDir = Join-Path $root 'build\release'
if (-not $SkipBuild) {
    Write-Host ''
    Write-Host '[1/4] 生成发布产物 ...' -ForegroundColor Yellow
    & cmake --build (Join-Path $root 'build') --target release
    if ($LASTEXITCODE -ne 0) { Write-Host '❌ 构建失败' -ForegroundColor Red; exit 1 }
} else {
    Write-Host ''
    Write-Host '[1/4] 跳过构建（-SkipBuild）' -ForegroundColor DarkGray
}

# ---- 2. 打包 ----
Write-Host ''
Write-Host '[2/4] 打包 ...' -ForegroundColor Yellow
$stage = Join-Path $root "build\pkg\$Version"
Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Path $stage -Force | Out-Null

Copy-Item (Join-Path $releaseDir 'include\mws.hpp') (Join-Path $stage 'mws.hpp') -Force
Copy-Item (Join-Path $releaseDir 'lib\libmws.a')  (Join-Path $stage 'libmws.a') -Force
Copy-Item (Join-Path $releaseDir 'README.md')       (Join-Path $stage 'README.md') -Force
Copy-Item (Join-Path $releaseDir 'QUICKSTART.md')   (Join-Path $stage 'QUICKSTART.md') -Force
Copy-Item (Join-Path $releaseDir 'examples')        (Join-Path $stage 'examples') -Recurse -Force
Copy-Item (Join-Path $root 'LICENSE')               (Join-Path $stage 'LICENSE') -Force
Copy-Item (Join-Path $root 'THIRD_PARTY_LICENSES.md') (Join-Path $stage 'THIRD_PARTY_LICENSES.md') -Force

Get-ChildItem $stage | ForEach-Object { Write-Host "      $($_.Name)" -ForegroundColor DarkGray }

$zip = Join-Path $root "build\pkg\mws-$Version.zip"
Remove-Item $zip -Force -ErrorAction SilentlyContinue
Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zip -Force
Write-Host "      -> mws-$Version.zip ($([math]::Round((Get-Item $zip).Length/1MB,2)) MB)" -ForegroundColor Green

# ---- 3. 打 tag 并推送 ----
Write-Host ''
Write-Host '[3/4] 推 tag ...' -ForegroundColor Yellow
# ⚠️ **PowerShell 的坑**：
#
#   `git push` 把正常输出（"To https://..."、"Everything up-to-date"）
#   写到 **stderr**。在 `$ErrorActionPreference = 'Stop'` 下，
#   PowerShell 会把它当成错误**直接中止脚本**——
#   即使 git 本身退出码是 0。
#
#   修法：
#     1. 用 `cmd /c` 包一层，把 stderr 重定向成 stdout
#     2. 调用期间临时把 `$ErrorActionPreference` 设成 'Continue'
#     3. 调用后立刻恢复
#   这样既能拿到输出，又不会被误判为错误；退出码仍然准确。
function Invoke-Git {
    param([string[]]$GitArgs)

    # 临时放宽 —— git 的正常输出走 stderr，Strict 模式下会炸
    $saved = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $out = & cmd.exe /c "git $($GitArgs -join ' ') 2>&1"
        $code = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $saved
    }
    return [pscustomobject]@{ Output = @($out); ExitCode = $code }
}

$tagExists = git tag -l $Version
if ($tagExists) {
    Write-Host "      tag $Version 已存在，跳过创建" -ForegroundColor DarkGray
} else {
    git tag -a $Version -m "mws $Version"
}

$push = Invoke-Git -GitArgs @('push', 'origin', $Version)
if ($push.ExitCode -ne 0) {
    Write-Host '      ❌ 推 tag 失败：' -ForegroundColor Red
    $push.Output | ForEach-Object { Write-Host "      $_" -ForegroundColor Red }
    exit 1
}
Write-Host "      ✅ $Version 已推送" -ForegroundColor Green

# ---- 4. 创建 Release ----
Write-Host ''
Write-Host '[4/4] 创建 Release ...' -ForegroundColor Yellow

if (-not $Notes) {
    $Notes = @"
## mws $Version

单头文件风格的 C++26 Web 框架。

### 下载

解压后只有两个文件是必需的：

| 文件 | 说明 |
|---|---|
| `mws.hpp` | 单头文件（服务端 + 客户端 + 第三方内容全内联） |
| `libmws.a` | 含全部依赖实现的单静态库 |

\`\`\`cpp
#include "mws.hpp"
\`\`\`

编译（MinGW GCC 16，C++26）：

\`\`\`bash
g++ -std=c++26 -I. your_app.cpp libmws.a -o your_app -lstdc++exp -lws2_32
\`\`\`

### 特性

- 事件驱动（单线程事件循环 + 线程池）
- C++26 反射 JSON（编译器不支持时用 ADL 自由函数等效替代）
- 完整 HTTP 客户端（连接池 / Keep-Alive / 重试 / 代理 / Cookie jar）
- WebSocket（服务端 + 客户端）、SSE Hub（断线重连）
- 中间件 + 后置切面（AOP）、声明式校验（错误全量收集）
- multipart 流式落盘 / 流式请求体（大文件不占内存）

### 已知限制

- **无 HTTPS / HTTP/2** —— 请用 nginx / Caddy 反代终止 TLS
- `std::println` 在 MinGW 上需要额外链接 `libstdc++exp`
- 第三方静态库是 MinGW 构建的，**仅 x86_64 Windows 可用**；
  其他平台请用 `tools/build_vendor.ps1` 自行重建

### 许可证

MIT（本项目）。第三方组件见 `THIRD_PARTY_LICENSES.md`
—— 其中 uWebSockets / uSockets 是 Apache-2.0。
"@
}

# 用 UTF-8 字节发请求（PowerShell 5.1 默认用系统代码页，中文会变 "?"）
$bodyObj = @{
    tag_name    = $Version
    name        = $Title
    body        = $Notes
    draft       = [bool]$Draft
    prerelease  = ($Version -notmatch '^v\d+\.\d+\.\d+$')
}
$json = $bodyObj | ConvertTo-Json -Depth 5 -Compress
$bytes = [System.Text.Encoding]::UTF8.GetBytes($json)

try {
    $r = Invoke-WebRequest -Uri "https://api.github.com/repos/$owner/$repo/releases" `
                            -Method Post -Headers $headers -Body $bytes `
                            -ContentType 'application/json; charset=utf-8' `
                            -UseBasicParsing -TimeoutSec 30
    $rel = ($r.Content | ConvertFrom-Json)
    Write-Host "      ✅ Release: $($rel.html_url)" -ForegroundColor Green
} catch {
    Write-Host "      ❌ 创建失败: $($_.Exception.Message)" -ForegroundColor Red
    if ($_.ErrorDetails.Message) { Write-Host "      $($_.ErrorDetails.Message)" -ForegroundColor Red }
    exit 1
}

# ---- 上传附件 ----
#
# upload_url 的格式是
#   https://uploads.github.com/repos/OWNER/REPO/releases/ID/assets{?name,label}
# 要把 `{?name,label}` 这段**模板后缀**去掉，
# 然后用 ?name=xxx 指定文件名。
#
# ⚠️ 文件名里的字符要做 URL 编码 —— 这里文件名是 ASCII，安全。
$uploadUrl = $rel.upload_url
if ($uploadUrl -match '\{.*\}$') {
    $uploadUrl = $uploadUrl.Substring(0, $uploadUrl.IndexOf('{'))
}
$uploadUrl = $uploadUrl.TrimEnd('/')

$assetName = "mws-$Version.zip"
$encodedName = [System.Uri]::EscapeDataString($assetName)
$fullUploadUrl = "$uploadUrl`?name=$encodedName"

Write-Host "      上传附件 $assetName ..." -ForegroundColor Yellow
Write-Host "      URL: $fullUploadUrl" -ForegroundColor DarkGray

$uploadHeaders = @{
    'Authorization' = "Bearer $token"
    'User-Agent'    = 'mws-release-script'
    'Content-Type'  = 'application/zip'
}
$assetBytes = [System.IO.File]::ReadAllBytes($zip)
try {
    $resp = Invoke-WebRequest -Uri $fullUploadUrl -Method Post -Headers $uploadHeaders `
                               -Body $assetBytes -UseBasicParsing -TimeoutSec 180
    $asset = ($resp.Content | ConvertFrom-Json)
    Write-Host "      ✅ 附件已上传: $assetName  ($([math]::Round($asset.size/1MB,2)) MB)" -ForegroundColor Green
    Write-Host "      下载: $($asset.browser_download_url)" -ForegroundColor DarkGray
} catch {
    Write-Host "      ⚠️ 附件上传失败: $($_.Exception.Message)" -ForegroundColor Yellow
    if ($_.ErrorDetails.Message) { Write-Host "      $($_.ErrorDetails.Message)" -ForegroundColor DarkGray }
    Write-Host '      （Release 已创建，可以手动上传）' -ForegroundColor DarkGray
}

Write-Host ''
Write-Host '=========================================================' -ForegroundColor Green
Write-Host " 发布完成: $($rel.html_url)" -ForegroundColor Green
Write-Host '=========================================================' -ForegroundColor Green
Write-Host ''
