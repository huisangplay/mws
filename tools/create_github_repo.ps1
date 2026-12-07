#!/usr/bin/env pwsh
# ===========================================================================
# tools/create_github_repo.ps1 —— 用 GitHub API 创建远程仓库
#
# 用途：不需要 gh CLI，也不必打开 GitHub Desktop ——
#       直接调用 REST API 建仓库，然后把本地分支推上去。
#
# 认证：从 GitHub Desktop / git-credential-manager 的
#       Windows 凭据管理器里取已有的凭据。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File tools/create_github_repo.ps1 \
#       -Name cpp_web_demo -Description "..." [-Private] [-DryRun]
# ===========================================================================
param(
    [string]$Name = 'cpp_web_demo',
    [string]$Description = '单头文件风格的 C++26 Web 框架（基于 uWebSockets）',
    [switch]$Private,
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

Write-Host ''
Write-Host '=========================================================' -ForegroundColor Cyan
Write-Host ' 创建 GitHub 远程仓库' -ForegroundColor Cyan
Write-Host '=========================================================' -ForegroundColor Cyan
Write-Host ''

# ---- 1. 取凭据 ----
#
# 优先用 git credential fill（会走 git-credential-manager，
# 它会去 Windows 凭据管理器里找 GitHub Desktop 存的 token）。
function Get-GitHubToken {
    # 找到带 credential helper 的 git
    $gitExe = 'git'
    $desktopGit = "$env:LOCALAPPDATA\GitHubDesktop\app-3.6.7\resources\app\git\cmd\git.exe"
    if (Test-Path $desktopGit) { $gitExe = $desktopGit }

    $inFile = Join-Path $env:TEMP ("cred_" + [guid]::NewGuid().ToString('N') + ".txt")
    # credential fill 读 stdin，PowerShell 的管道会加 BOM/改行尾，
    # 所以写成文件再用 cmd 的 type 喂过去。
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
        $err = $p.StandardError.ReadToEnd()
        $p.WaitForExit()

        if ($out -match '(?m)^password=(.+)$') {
            return $Matches[1].Trim()
        }
        Write-Host "credential fill 失败: $err" -ForegroundColor DarkGray
    } catch {
        Write-Host "取凭据异常: $_" -ForegroundColor DarkGray
    } finally {
        Remove-Item $inFile -Force -ErrorAction SilentlyContinue
    }
    return $null
}

Write-Host '[1/4] 读取凭据 ...' -ForegroundColor Yellow
$token = Get-GitHubToken
if (-not $token) {
    Write-Host ''
    Write-Host '❌ 拿不到 GitHub 凭据。' -ForegroundColor Red
    Write-Host ''
    Write-Host '   请任选一种方式提供：' -ForegroundColor Yellow
    Write-Host '     A. 在 GitHub Desktop 里登录一次（最简单）' -ForegroundColor Yellow
    Write-Host '     B. 设置环境变量 GITHUB_TOKEN 后重跑：' -ForegroundColor Yellow
    Write-Host '        $env:GITHUB_TOKEN = "ghp_xxx"' -ForegroundColor DarkGray
    Write-Host '     C. 用 Personal Access Token 创建仓库：' -ForegroundColor Yellow
    Write-Host '        https://github.com/settings/tokens' -ForegroundColor DarkGray
    exit 1
}

# ---- 2. 确认身份 ----
Write-Host '[2/4] 确认身份 ...' -ForegroundColor Yellow
$headers = @{
    'Authorization' = "Bearer $token"
    'User-Agent'    = 'mws-release-script'
    'Accept'        = 'application/vnd.github+json'
    'X-GitHub-Api-Version' = '2022-11-28'
}

try {
    $me = Invoke-RestMethod -Uri 'https://api.github.com/user' -Headers $headers -TimeoutSec 20
    Write-Host "      ✅ 登录账号: $($me.login)  ($($me.name))" -ForegroundColor Green
    $owner = $me.login
} catch {
    Write-Host "❌ 身份校验失败: $($_.Exception.Message)" -ForegroundColor Red
    exit 1
}

# ---- 3. 仓库名冲突检查 ----
Write-Host '[3/4] 检查仓库名 ...' -ForegroundColor Yellow
$repoName = $Name
try {
    $existing = Invoke-RestMethod -Uri "https://api.github.com/repos/$owner/$repoName" -Headers $headers -TimeoutSec 20
    $vis = '公开'
    if ($existing.private) { $vis = '私有' }
    Write-Host "      ⚠️ 仓库 $owner/$repoName 已存在（$vis）" -ForegroundColor Yellow
    Write-Host '      将直接推送到它。' -ForegroundColor DarkGray
    $repoName = $existing.name
} catch {
    Write-Host "      仓库名可用: $owner/$repoName" -ForegroundColor Green
}

# ---- 4. 创建仓库 ----
Write-Host '[4/4] 创建仓库 ...' -ForegroundColor Yellow
$remoteUrl = "https://github.com/$owner/$repoName.git"

if ($DryRun) {
    $vis = '公开'
    if ($Private) { $vis = '私有' }
    Write-Host ''
    Write-Host "DRY-RUN：将创建 $owner/$repoName（$vis）" -ForegroundColor Yellow
    Write-Host "远端地址: $remoteUrl" -ForegroundColor DarkGray
    exit 0
}

if ($repoName -eq $Name) {
    $body = @{
        name        = $Name
        description = $Description
        private     = [bool]$Private
        auto_init   = $false          # 已有本地历史，不要自动初始化
        has_issues  = $true
        has_wiki    = $false
    } | ConvertTo-Json

    try {
        $repo = Invoke-RestMethod -Uri 'https://api.github.com/user/repos' -Method Post -Headers $headers -Body $body -ContentType 'application/json' -TimeoutSec 30
        Write-Host "      ✅ 已创建: $($repo.html_url)" -ForegroundColor Green
    } catch {
        Write-Host "❌ 创建失败: $($_.Exception.Message)" -ForegroundColor Red
        if ($_.ErrorDetails.Message) { Write-Host "   $($_.ErrorDetails.Message)" -ForegroundColor Red }
        exit 1
    }
}

Write-Host ''
Write-Host '=========================================================' -ForegroundColor Green
Write-Host ' 仓库就绪' -ForegroundColor Green
Write-Host "   $owner/$repoName"
Write-Host "   $remoteUrl"
Write-Host '=========================================================' -ForegroundColor Green
Write-Host ''

# 记录给后续脚本用
@{ owner = $owner; repo = $repoName; remote = $remoteUrl; token = $token } |
    ConvertTo-Json | Set-Content (Join-Path $root '.git\repo_info.json') -Encoding UTF8

Write-Host '远端信息已存到 .git/repo_info.json' -ForegroundColor DarkGray
Write-Host ''
