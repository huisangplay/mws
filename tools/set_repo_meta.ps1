#!/usr/bin/env pwsh
# ===========================================================================
# tools/set_repo_meta.ps1 —— 设置 GitHub 仓库元信息（描述 / Topics）
#
# ⚠️ 编码坑（踩过才知道）：
#
#   Windows PowerShell 5.1 的 `Invoke-RestMethod` 默认用 **ASCII/系统代码页**
#   发送请求体，不是 UTF-8。
#   于是中文描述发过去变成一串 "???"。
#
#   修法：自己构造 UTF-8 字节，用 `Invoke-WebRequest` 传 `-Body $bytes`，
#         并把 ContentType 明确写成 "application/json; charset=utf-8"。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File tools/set_repo_meta.ps1
# ===========================================================================
param(
    [string]$Description = '单头文件风格的 C++26 Web 框架 —— 基于 uWebSockets/uSockets，事件驱动 + C++26 反射 JSON + 完整客户端 + SSE/WS/中间件/校验',
    [string[]]$Topics = @(
        'cpp26', 'cpp', 'web-framework', 'http-server', 'websocket',
        'sse', 'json', 'reflection', 'uwebsockets', 'header-only',
        'single-header', 'web-server', 'async-io'
    )
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

# ---- 取 token ----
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

# ---- UTF-8 JSON 请求 ----
#
# 关键：把 JSON 字符串编码成 UTF-8 字节再发。
# 直接传字符串的话，PowerShell 5.1 会用系统代码页编码，中文全变 "?"。
function Invoke-JsonApi {
    param(
        [string]$Uri,
        [string]$Method = 'GET',
        $Body
    )
    $headers = @{
        'Authorization' = "Bearer $script:Token"
        'User-Agent'    = 'mws-release-script'
        'Accept'        = 'application/vnd.github+json'
        'X-GitHub-Api-Version' = '2022-11-28'
    }
    if ($null -ne $Body) {
        $json = ($Body | ConvertTo-Json -Depth 5 -Compress)
        $bytes = [System.Text.Encoding]::UTF8.GetBytes($json)
        $r = Invoke-WebRequest -Uri $Uri -Method $Method -Headers $headers `
                              -Body $bytes -ContentType 'application/json; charset=utf-8' `
                              -UseBasicParsing -TimeoutSec 30
        return ($r.Content | ConvertFrom-Json)
    }
    $r = Invoke-WebRequest -Uri $Uri -Method $Method -Headers $headers -UseBasicParsing -TimeoutSec 30
    return ($r.Content | ConvertFrom-Json)
}

Write-Host ''
Write-Host '=========================================================' -ForegroundColor Cyan
Write-Host ' 设置 GitHub 仓库元信息' -ForegroundColor Cyan
Write-Host '=========================================================' -ForegroundColor Cyan
Write-Host ''

$script:Token = Get-GitHubToken
if (-not $script:Token) {
    Write-Host '❌ 拿不到凭据' -ForegroundColor Red
    exit 1
}

$me = Invoke-JsonApi -Uri 'https://api.github.com/user'
Write-Host "账号: $($me.login)" -ForegroundColor Green
$owner = $me.login
$repo  = 'mws'

# ---- 描述 ----
Write-Host ''
Write-Host '[1/2] 设置描述 ...' -ForegroundColor Yellow
$r = Invoke-JsonApi -Uri "https://api.github.com/repos/$owner/$repo" -Method 'PATCH' `
                     -Body @{ description = $Description }
Write-Host "  ✅ $description" -ForegroundColor Green
Write-Host "     $Description" -ForegroundColor DarkGray

# ---- Topics ----
Write-Host ''
Write-Host '[2/2] 设置 Topics ...' -ForegroundColor Yellow
$r = Invoke-JsonApi -Uri "https://api.github.com/repos/$owner/$repo/topics" -Method 'PUT' `
                     -Body @{ names = $Topics }
Write-Host "  ✅ $($r.names -join ', ')" -ForegroundColor Green

# ---- 校验 ----
Write-Host ''
Write-Host '=== 最终确认 ===' -ForegroundColor Cyan
$r = Invoke-JsonApi -Uri "https://api.github.com/repos/$owner/$repo"
Write-Host "  仓库:     $($r.full_name)" -ForegroundColor Green
Write-Host "  描述:     $($r.description)" -ForegroundColor Green
Write-Host "  可见性:   $(if($r.private){'私有'}else{'公开'})" -ForegroundColor Green
Write-Host "  默认分支: $($r.default_branch)" -ForegroundColor Green
Write-Host "  License:  $(if($r.license){$r.license.spdx_id}else{'未识别'})" -ForegroundColor Green
Write-Host "  URL:      $($r.html_url)" -ForegroundColor Green
Write-Host ''
