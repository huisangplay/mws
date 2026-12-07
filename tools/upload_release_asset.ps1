#!/usr/bin/env pwsh
# ===========================================================================
# tools/upload_release_asset.ps1 —— 给已有 Release 补传附件
#
# 用途：publish_release.ps1 已经创建了 Release，但附件上传失败时，
#       用这个脚本单独补传（不用重新走整个发布流程）。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File tools/upload_release_asset.ps1 `
#       -Version v0.1.0 -AssetPath build\pkg\mws-v0.1.0.zip
# ===========================================================================
param(
    [string]$Version = 'v0.1.0',
    [string]$AssetPath = '',
    [string]$Repo = 'mws'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

if (-not $AssetPath) {
    $AssetPath = "build\pkg\mws-$Version.zip"
}
$AssetPath = Join-Path $root $AssetPath
if (-not (Test-Path $AssetPath)) {
    Write-Host "❌ 找不到附件: $AssetPath" -ForegroundColor Red
    exit 1
}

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

# ---- 找 Release ----
$rels = Invoke-RestMethod -Uri "https://api.github.com/repos/$owner/$Repo/releases" -Headers $headers -TimeoutSec 20
$rel = $rels | Where-Object { $_.tag_name -eq $Version } | Select-Object -First 1
if (-not $rel) {
    Write-Host "❌ 找不到 tag 为 $Version 的 Release" -ForegroundColor Red
    exit 1
}
Write-Host "Release: $($rel.html_url)" -ForegroundColor Green

# ---- 已有的同名附件先删掉（否则 422）----
$assetName = [System.IO.Path]::GetFileName($AssetPath)
foreach ($a in $rel.assets) {
    if ($a.name -eq $assetName) {
        Write-Host "删除已存在的同名附件: $assetName" -ForegroundColor DarkGray
        try {
            Invoke-WebRequest -Uri "https://api.github.com/repos/$owner/$Repo/releases/assets/$($a.id)" `
                              -Method Delete -Headers $headers -UseBasicParsing -TimeoutSec 30 | Out-Null
        } catch {
            Write-Host "  ⚠️ 删除失败: $($_.Exception.Message)" -ForegroundColor Yellow
        }
    }
}

# ---- 上传 ----
$uploadUrl = $rel.upload_url
if ($uploadUrl -match '\{') {
    $uploadUrl = $uploadUrl.Substring(0, $uploadUrl.IndexOf('{'))
}
$uploadUrl = $uploadUrl.TrimEnd('/')
$fullUrl = "$uploadUrl`?name=$([System.Uri]::EscapeDataString($assetName))"

Write-Host "上传: $assetName ($([math]::Round((Get-Item $AssetPath).Length/1MB,2)) MB)" -ForegroundColor Yellow

$uploadHeaders = @{
    'Authorization' = "Bearer $token"
    'User-Agent'    = 'mws-release-script'
    'Content-Type'  = 'application/zip'
}

try {
    $bytes = [System.IO.File]::ReadAllBytes($AssetPath)
    $resp = Invoke-WebRequest -Uri $fullUrl -Method Post -Headers $uploadHeaders `
                               -Body $bytes -UseBasicParsing -TimeoutSec 180
    $asset = ($resp.Content | ConvertFrom-Json)
    Write-Host ''
    Write-Host "✅ 上传成功" -ForegroundColor Green
    Write-Host "   名称: $($asset.name)"
    Write-Host "   大小: $([math]::Round($asset.size/1MB,2)) MB"
    Write-Host "   下载: $($asset.browser_download_url)" -ForegroundColor Cyan
} catch {
    Write-Host "❌ 上传失败: $($_.Exception.Message)" -ForegroundColor Red
    if ($_.ErrorDetails.Message) { Write-Host "   $($_.ErrorDetails.Message)" -ForegroundColor Red }
    exit 1
}
