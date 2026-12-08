#!/usr/bin/env pwsh
# ===========================================================================
# tools/make_release.ps1 —— 一键生成发布包（单头文件 + 单静态库）
#
# 用法：
#     pwsh tools/make_release.ps1
#     pwsh tools/make_release.ps1 -OutputDir D:\somewhere
#
# 产物（默认 build/release/）：
#     include/mws.hpp      单头文件（第三方内容已内联）
#     lib/libmws.a         单静态库（第三方实现）
#
# **别人拿到这个库，只需要拷贝这两个文件。**
#
# 脚本会：
#   1. 配置 + 构建（如果需要）
#   2. 生成发布包（含隔离目录冒烟测试）
#   3. 可选：打成一个 zip，方便直接发给别人
# ===========================================================================
[CmdletBinding()]
param(
    # 输出目录（默认 build/release）
    [string]$OutputDir,

    # 打包成 zip
    [switch]$Zip,

    # 只生成，不跑冒烟测试
    [switch]$SkipTest,

    # 强制重新配置
    [switch]$Reconfigure
)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

if (-not $OutputDir) {
    $OutputDir = Join-Path $root 'build/release'
}
# 统一成绝对路径（目录不存在就创建）
if (-not [System.IO.Path]::IsPathRooted($OutputDir)) {
    $OutputDir = Join-Path $root $OutputDir
}
if (-not (Test-Path -LiteralPath $OutputDir)) {
    New-Item -ItemType Directory -Path $OutputDir -Force | Out-Null
}
$OutputDir = (Resolve-Path -LiteralPath $OutputDir).Path

$buildDir = Join-Path $root 'build'

Write-Host ''
Write-Host '=========================================================' -ForegroundColor Cyan
Write-Host ' mws 发布包生成器' -ForegroundColor Cyan
Write-Host ' 产物：单头文件 + 单静态库（只需这两个文件）' -ForegroundColor Cyan
Write-Host '=========================================================' -ForegroundColor Cyan
Write-Host ''

# ---------------------------------------------------------------------------
# 1. 配置
#
#    注意 $LASTEXITCODE 的坑：跳过配置的分支里它还留着**上一次**外部命令
#    的退出码，可能非 0。所以只在**真的跑了** cmake 的分支里检查。
# ---------------------------------------------------------------------------
$cmakeArgs = @('-S', $root, '-B', $buildDir, '-DCMAKE_BUILD_TYPE=Release')
$hasCache = Test-Path (Join-Path $buildDir 'CMakeCache.txt')

if ($hasCache -and (-not $Reconfigure)) {
    Write-Host '[1/3] 已有构建目录，跳过配置' -ForegroundColor Yellow
} else {
    Write-Host '[1/3] 配置 CMake ...' -ForegroundColor Yellow
    & cmake @cmakeArgs
    if ($LASTEXITCODE -ne 0) { throw "CMake 配置失败" }
}

# ---------------------------------------------------------------------------
# 2. 生成发布包
#
#    release target 内部会：
#      * 合并我们的模块 + 第三方头文件 -> 单头文件
#      * 打包第三方静态库 -> 单静态库
#      * 在隔离目录里编译 + 跑端到端冒烟测试
# ---------------------------------------------------------------------------
Write-Host '[2/3] 生成发布包（内含隔离目录冒烟测试） ...' -ForegroundColor Yellow
if ($SkipTest) {
    Write-Host '     (已指定 -SkipTest，跳过冒烟测试)' -ForegroundColor DarkGray
    & cmake --build $buildDir --target release_fast
} else {
    & cmake --build $buildDir --target release
}
if ($LASTEXITCODE -ne 0) { throw "发布包生成失败（冒烟测试没通过）" }
# ---------------------------------------------------------------------------
# 3. 校验产物
# ---------------------------------------------------------------------------
$inc = Join-Path $OutputDir 'include'
$lib = Join-Path $OutputDir 'lib'

if (-not (Test-Path (Join-Path $inc 'mws.hpp'))) { throw "缺少 mws.hpp" }
if (-not (Test-Path (Join-Path $lib 'libmws.a'))) { throw "缺少 libmws.a" }

# include 目录里必须只有 mws.hpp
$extra = Get-ChildItem $inc -File | Where-Object { $_.Name -ne 'mws.hpp' }
if ($extra) {
    throw "include 目录里有多余文件：$($extra.Name -join ', ')"
}

Write-Host ''
Write-Host '---------------------------------------------------------' -ForegroundColor Green
Write-Host ' 发布包就绪' -ForegroundColor Green
Write-Host '---------------------------------------------------------' -ForegroundColor Green
Get-ChildItem $OutputDir -Recurse -File |
    Where-Object { $_.Extension -in '.hpp', '.a' } |
    ForEach-Object {
        '{0,12:N0}  {1}' -f $_.Length, $_.FullName.Replace($OutputDir + '\', '')
    }
Write-Host ''
Write-Host ' 用法：' -ForegroundColor Cyan
Write-Host '   拷贝 include/mws.hpp 和 lib/libmws.a 到你的项目'
Write-Host '   #include <mws.hpp>'
Write-Host '   g++ -std=c++26 main.cpp -I include lib/libmws.a -o app \'
Write-Host '       -lws2_32 -liphlpapi -ladvapi32 -luserenv -lpsapi \'
Write-Host '       -ldbghelp -lshell32 -lole32 -luser32'
Write-Host ''

# ---------------------------------------------------------------------------
# 4. 可选：打 zip
# ---------------------------------------------------------------------------
if ($Zip) {
    # ⚠️ 变量名不能叫 $zip ——
    #
    # PowerShell 变量名**大小写不敏感**，而 param() 里已经有 [switch]$Zip。
    # 这里再赋值 $zip 会把那个 switch **覆盖成字符串**，
    # 脚本结束时 PowerShell 要把它转回 SwitchParameter 就报错了：
    #     Cannot convert value "System.String" to type "SwitchParameter"
    #
    # 所以这里用 $zipPath，彻底避开和参数重名。
    $zipPath = Join-Path $root 'build/mws-release.zip'
    Write-Host "打包 -> $zipPath" -ForegroundColor Yellow
    if (Test-Path $zipPath) { Remove-Item $zipPath -Force }

    # 只打包两个文件（+ README）
    #
    # staging 目录名就是 zip 解压后的根目录名 ——
    # 用 mws-release（而不是 .zipstage），
    # 这样别人解压出来是 mws-release/include/mws.hpp，看着舒服。
    $staging = Join-Path $root 'build/mws-release'
    Remove-Item $staging -Recurse -Force -ErrorAction SilentlyContinue
    $stageInc = Join-Path $staging 'include'
    $stageLib = Join-Path $staging 'lib'
    New-Item -ItemType Directory -Path $stageInc -Force | Out-Null
    New-Item -ItemType Directory -Path $stageLib -Force | Out-Null

    Copy-Item (Join-Path $inc 'mws.hpp')  (Join-Path $stageInc 'mws.hpp')
    Copy-Item (Join-Path $lib 'libmws.a') (Join-Path $stageLib 'libmws.a')

    foreach ($doc in @('README.md', 'QUICKSTART.md', 'LICENSE', 'THIRD_PARTY_LICENSES.md')) {
        Copy-Item (Join-Path $OutputDir $doc) (Join-Path $staging $doc)
    }
    Copy-Item (Join-Path $OutputDir 'examples') (Join-Path $staging 'examples') -Recurse

    # 直接打包 staging 目录本身 —— 这样 zip 里的结构是
    #     include/mws.hpp
    #     lib/libmws.a
    #     README.md
    Compress-Archive -Path $staging -DestinationPath $zipPath -Force

    Remove-Item $staging -Recurse -Force
    '{0,12:N0}  {1}' -f (Get-Item $zipPath).Length, $zipPath
    Write-Host ''
}
