#!/usr/bin/env pwsh
# ===========================================================================
# tools/build_asan.ps1 —— 一键构建 ASan/UBSan 配置
#
# 用途：在 Windows 上跑内存安全检查。
#
# ⚠️ 平台限制（重要）：
#
#   编译器         C++26 反射   ASan/UBSan 运行时
#   -------------  -----------  -------------------
#   GCC 16 MinGW   ✅ 有        ❌ 没有（无 libasan/libubsan）
#   Clang 23 MSVC  ❌ 没有      ✅ 有（clang_rt.asan_dynamic.dll）
#
#   => ASan 构建**只能覆盖不依赖 C++26 反射的代码**。
#      依赖反射的测试（json_dom / json_reflect / property_fuzz 等）
#      在这个配置下编不过 —— 这是平台限制，不是库的缺陷。
#
# 用法：
#     pwsh tools/build_asan.ps1
#     pwsh tools/build_asan.ps1 -RunTests
# ===========================================================================
param(
    [string]$BuildDir = 'build/asan2',
    [switch]$RunTests,
    [switch]$KeepGoing
)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

# ---- 路径 ----
#
# ⚠️ **必须用 8.3 短路径** ——
#
#   完整路径是 "C:/Program Files/Microsoft Visual Studio/..."，
#   里面有空格。传给 cmake 时引号会被吃掉（PowerShell 参数拆分），
#   linker 收到的是 "/LIBPATH:C:/Program" —— 路径被空格截断，
#   于是报：
#       undefined symbol: ___chkstk_ms
#       undefined symbol: fprintf
#
#   8.3 短路径没有空格，绕开这个问题。
$clang     = 'C:/Users/Administrator/AppData/Local/Programs/LLVM/LLVM/bin/clang.exe'
$clangxx   = 'C:/Users/Administrator/AppData/Local/Programs/LLVM/LLVM/bin/clang++.exe'
$ninja     = 'C:/Tool/CPP/mingw64/bin/ninja.exe'

# 用 COM 对象拿 8.3 短路径（拿不到就退回原路径）
function Get-ShortPath([string]$p) {
    try {
        $fso = New-Object -ComObject Scripting.FileSystemObject
        $short = $fso.GetFolder($p).ShortPath
        if ($short) { return ($short -replace '\\', '/') }
    } catch {
        # 拿不到就用原路径
    }
    return ($p -replace '\\', '/')
}

$msvcLib = Get-ShortPath 'C:\Program Files\Microsoft Visual Studio\18\Insiders\VC\Tools\MSVC\14.52.37025\lib\x64'
$ucrtLib = Get-ShortPath 'C:\Program Files (x86)\Windows Kits\10\Lib\10.0.26100.0\ucrt\x64'
$umLib   = Get-ShortPath 'C:\Program Files (x86)\Windows Kits\10\Lib\10.0.26100.0\um\x64'

$sanFlags  = '-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined'

# 链接标志：MSVC 的 .lib 用 -Wl, 传（clang 会原样转给 lld-link）
#
# ⚠️ 不能用 /link: —— clang 会把 "/link:C:/Program" 整体当成一个文件名，
#    路径里的空格直接把它截断了。
#    -Wl, 的形式 clang 会正确地按逗号切分，每个 -Wl,X 变成一个独立参数。
$linkFlags = '-fsanitize=address,undefined'
$linkFlags += " -Wl,/LIBPATH:$msvcLib"
$linkFlags += " -Wl,/LIBPATH:$ucrtLib"
$linkFlags += " -Wl,/LIBPATH:$umLib"

Write-Host ''
Write-Host '=========================================================' -ForegroundColor Cyan
Write-Host ' ASan / UBSan 构建' -ForegroundColor Cyan
Write-Host ' （只覆盖不依赖 C++26 反射的代码 —— 平台限制）' -ForegroundColor DarkGray
Write-Host '=========================================================' -ForegroundColor Cyan
Write-Host ''

# ---- 配置 ----
$buildPath = Join-Path $root $BuildDir
if (Test-Path $buildPath) {
    Remove-Item $buildPath -Recurse -Force
}

$args = @(
    '-S', $root,
    '-B', $buildPath,
    '-G', 'Ninja',
    "-DCMAKE_MAKE_PROGRAM=$ninja",
    "-DCMAKE_C_COMPILER=$clang",
    "-DCMAKE_CXX_COMPILER=$clangxx",
    '-DCMAKE_BUILD_TYPE=RelWithDebInfo',
    "-DCMAKE_C_FLAGS=$sanFlags",
    "-DCMAKE_CXX_FLAGS=$sanFlags",
    "-DCMAKE_EXE_LINKER_FLAGS=$linkFlags"
)

Write-Host '[1/3] 配置 ...' -ForegroundColor Yellow
& cmake @args
if ($LASTEXITCODE -ne 0) { throw '配置失败' }

# ---- 构建 ----
Write-Host '[2/3] 构建 ...' -ForegroundColor Yellow
& cmake --build $buildPath -j 8
$buildFailed = $LASTEXITCODE -ne 0

if ($buildFailed) {
    Write-Host ''
    Write-Host '⚠️ 部分目标构建失败（预期之内：依赖 C++26 反射的测试）' -ForegroundColor Yellow
    Write-Host '   下面会把能编出来的目标逐个跑一遍。' -ForegroundColor Yellow
    Write-Host ''
}

# ---- 跑测试 ----
if ($RunTests) {
    Write-Host '[3/3] 跑测试 ...' -ForegroundColor Yellow

    # 找出所有实际产出的 .exe
    $exes = Get-ChildItem $buildPath -Filter '*.exe' -File -ErrorAction SilentlyContinue

    $pass = 0
    $fail = 0
    $failed = @()

    foreach ($exe in $exes) {
        Write-Host ("  -> {0}" -f $exe.Name) -ForegroundColor DarkGray
        $out = & $exe.FullName 2>&1
        $code = $LASTEXITCODE

        # ASan/UBSan 的报错会出现在输出里
        $hasSanError = ($out -join "`n") -match 'AddressSanitizer|runtime error:|LeakSanitizer'

        if ($code -eq 0 -and -not $hasSanError) {
            $pass++
        } else {
            $fail++
            $failed += $exe.Name
            Write-Host "     !! 失败 (exit=$code)" -ForegroundColor Red
            $out | Select-Object -First 15 | ForEach-Object { Write-Host "        $_" -ForegroundColor Red }
        }
    }

    Write-Host ''
    Write-Host '---------------------------------------------------------' -ForegroundColor Green
    Write-Host (" 通过={0}  失败={1}  总计={2}" -f $pass, $fail, $exes.Count) -ForegroundColor Green
    Write-Host '---------------------------------------------------------' -ForegroundColor Green

    if ($failed.Count -gt 0) {
        Write-Host " 失败的: $($failed -join ', ')" -ForegroundColor Red
    }
} else {
    Write-Host '[3/3] 跳过测试（加 -RunTests 启用）' -ForegroundColor DarkGray
}

Write-Host ''
