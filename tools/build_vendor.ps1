# ===========================================================================
# tools/build_vendor.ps1 —— 重新生成 vendor/（本地依赖）
#
# vendor/ 里放的是「头文件 + 预编译静态库」，用来做**完全离线**的构建。
#
# 什么时候需要跑这个脚本？
#   * 换了编译器 / 换了 ABI（比如从 MinGW 换到 MSVC）—— 静态库不兼容，必须重编
#   * 升级了依赖版本
#   * vendor/ 被人删了或者坏了
#
# 平时不用跑 —— 仓库里已经有现成的 vendor/，直接 cmake 就能编。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File tools/build_vendor.ps1
#   powershell -ExecutionPolicy Bypass -File tools/build_vendor.ps1 -Force   # 重新下载
# ===========================================================================
param(
  # 强制重新下载依赖源码（默认复用 build/_deps 里已有的）
  [switch]$Force
)

$ErrorActionPreference = "Stop"
Set-Location (Join-Path $PSScriptRoot "..")

$root      = (Get-Location).Path
$depsDir   = Join-Path $root "build\_deps"
$vendorDir = Join-Path $root "vendor"
$vInc      = Join-Path $vendorDir "include"
$vLib      = Join-Path $vendorDir "lib"

# 依赖版本（必须和 CMakeLists.txt 里联网分支的 tag 一致）
$deps = @(
  @{ name = "usockets";    repo = "https://github.com/uNetworking/uSockets.git";    tag = "v0.8.8" }
  @{ name = "uwebsockets"; repo = "https://github.com/uNetworking/uWebSockets.git"; tag = "v20.81.0" }
  @{ name = "zlib";        repo = "https://github.com/madler/zlib.git";             tag = "v1.3.1" }
  @{ name = "zlib-ng";     repo = "https://github.com/zlib-ng/zlib-ng.git";         tag = "2.3.3" }
  @{ name = "curl";        repo = "https://github.com/curl/curl.git";              tag = "curl-8_24_0" }
  @{ name = "tomlplusplus"; repo = "https://github.com/marzer/tomlplusplus.git";   tag = "v3.5.1" }
  @{ name = "brotli";      repo = "https://github.com/google/brotli.git";          tag = "v1.1.0" }
  @{ name = "zstd";        repo = "https://github.com/facebook/zstd.git";          tag = "v1.5.7" }
  @{ name = "libuv";       repo = "https://github.com/libuv/libuv.git";            tag = "v1.51.0" }
)

Write-Host "=================================================="
Write-Host " 重新生成 vendor/（本地依赖）"
Write-Host "=================================================="

# ---------------------------------------------------------------------------
# 1. 确保依赖源码在本地
# ---------------------------------------------------------------------------
if ($Force -and (Test-Path $depsDir)) {
  Write-Host "[1/4] 清理旧源码 ..."
  Remove-Item $depsDir -Recurse -Force -ErrorAction SilentlyContinue
}

New-Item -ItemType Directory -Force -Path $depsDir | Out-Null

foreach ($d in $deps) {
  $src = Join-Path $depsDir "$($d.name)-src"
  if (Test-Path (Join-Path $src ".git")) {
    Write-Host "  [skip] $($d.name) 已有源码"
    continue
  }
  Write-Host "  [get ] $($d.name) $($d.tag) ..."
  git clone --depth 1 --branch $d.tag $d.repo $src 2>&1 | Out-Null
  if (-not (Test-Path $src)) {
    throw "下载失败: $($d.name) —— 检查网络或手动 clone 到 $src"
  }
}

# ---------------------------------------------------------------------------
# 2. 用 FetchContent 编译出静态库
# ---------------------------------------------------------------------------
Write-Host "[2/4] 编译静态库（会走一次 FetchContent）..."

# 单独跑一次 CMake 来把依赖编出来
$fetchBuild = Join-Path $root "build\_vendor_build"
New-Item -ItemType Directory -Force -Path $fetchBuild | Out-Null

Push-Location $fetchBuild
try {
  cmake -G Ninja `
    -DCMAKE_BUILD_TYPE=Release `
    -DBUILD_SHARED_LIBS=OFF `
    -DBROTLI_BUILD_TOOLS=OFF `
    -DZSTD_BUILD_SHARED=OFF `
    -DZSTD_BUILD_PROGRAMS=OFF `
    -DZSTD_BUILD_TESTS=OFF `
    -DZSTD_BUILD_CONTRIB=OFF `
    -DFETCHCONTENT_SOURCE_DIR_USOCKETS="$depsDir\usockets-src" `
    -DFETCHCONTENT_SOURCE_DIR_UWEBSOCKETS="$depsDir\uwebsockets-src" `
    -DFETCHCONTENT_SOURCE_DIR_ZLIB="$depsDir\zlib-src" `
    -DFETCHCONTENT_SOURCE_DIR_ZLIB_NG="$depsDir\zlib-ng-src" `
    -DFETCHCONTENT_SOURCE_DIR_CURL="$depsDir\curl-src" `
    -DFETCHCONTENT_SOURCE_DIR_TOMLPLUSPLUS="$depsDir\tomlplusplus-src" `
    -DFETCHCONTENT_FULLY_DISCONNECTED=OFF `
    ..\..\CMakeLists.txt 2>&1 | Out-Null

  cmake --build . --target uSockets zlibstatic uv_a libcurl_static tomlplusplus_static brotlienc brotlidec brotlicommon 2>&1 | Out-Null
  if (TARGET -ne $null) { }
} finally {
  Pop-Location
}

# ---------------------------------------------------------------------------
# 3. 收集头文件
# ---------------------------------------------------------------------------
Write-Host "[3/4] 收集头文件 ..."

New-Item -ItemType Directory -Force -Path $vInc, $vLib | Out-Null
foreach ($sub in @("uWebSockets", "uSockets", "zlib", "zlib-ng", "curl", "toml++", "brotli", "zstd", "libuv")) {
  New-Item -ItemType Directory -Force -Path (Join-Path $vInc $sub) | Out-Null
}

Copy-Item "$depsDir\uwebsockets-src\src\*.h"  "$vInc\uWebSockets\" -Force
Copy-Item "$depsDir\usockets-src\src\libusockets.h" "$vInc\uSockets\" -Force
Copy-Item "$depsDir\zlib-src\*.h"             "$vInc\zlib\" -Force
Copy-Item "$depsDir\curl-src\include\curl\*.h" "$vInc\curl\" -Force
Copy-Item "$depsDir\tomlplusplus-src\include\toml++\*.hpp" "$vInc\toml++\" -Force
Copy-Item "$depsDir\tomlplusplus-src\include\toml++\*.h" "$vInc\toml++\" -Force -ErrorAction SilentlyContinue
Copy-Item "$depsDir\tomlplusplus-src\include\toml++\impl\*.hpp" "$vInc\toml++\impl\" -Force
Copy-Item "$depsDir\tomlplusplus-src\include\toml++\impl\*.inl" "$vInc\toml++\impl\" -Force
Copy-Item "$depsDir\brotli-src\c\include\brotli\*.h" "$vInc\brotli\" -Force
Copy-Item "$depsDir\zstd-src\lib\zstd.h"      "$vInc\zstd\" -Force
Copy-Item "$depsDir\zstd-src\lib\zstd_errors.h" "$vInc\zstd\" -Force -ErrorAction SilentlyContinue
Copy-Item "$depsDir\libuv-src\include\uv.h"   "$vInc\libuv\" -Force
Copy-Item "$depsDir\libuv-src\include\uv\*.h"  "$vInc\libuv\" -Force

# zconf.h 是 CMake 生成的，源码树里没有
$zconf = Get-ChildItem "$depsDir\zlib-build\zconf.h" -ErrorAction SilentlyContinue
if ($zconf) { Copy-Item $zconf.FullName "$vInc\zlib\" -Force }
foreach ($h in @('zlib.h','zconf.h','zlib_name_mangling.h')) {
  $generated = Get-ChildItem "$depsDir\zlib-ng-build\$h" -ErrorAction SilentlyContinue
  if ($generated) { Copy-Item $generated.FullName "$vInc\zlib-ng\" -Force }
}

# ---------------------------------------------------------------------------
# 4. 收集静态库
# ---------------------------------------------------------------------------
Write-Host "[4/4] 收集静态库 ..."

$libs = @{
  "libuSockets.a"     = @("$fetchBuild\libuSockets.a", "$depsDir\usockets-build\libuSockets.a")
  "libuv.a"           = @("$depsDir\libuv-build\libuv.a")
  "libzlibstatic.a"   = @("$depsDir\zlib-build\libzlibstatic.a")
  "libzlibng.a"       = @("$depsDir\zlib-ng-build\libz.a")
  "libcurl.a"         = @("$fetchBuild\lib\libcurl.a", "$depsDir\curl-build\lib\libcurl.a")
  "libtomlplusplus.a" = @("$depsDir\tomlplusplus-build\libtomlplusplus.a", "$fetchBuild\libtomlplusplus.a")
  "libbrotlicommon.a" = @("$depsDir\brotli-build\libbrotlicommon.a")
  "libbrotlidec.a"    = @("$depsDir\brotli-build\libbrotlidec.a")
  "libbrotlienc.a"    = @("$depsDir\brotli-build\libbrotlienc.a")
  "libzstd.a"         = @("$depsDir\zstd-build\lib\libzstd.a")
}

foreach ($name in $libs.Keys) {
  $found = $false
  foreach ($cand in $libs[$name]) {
    if (Test-Path $cand) { Copy-Item $cand (Join-Path $vLib $name) -Force; $found = $true; break }
  }
  if (-not $found) {
    Write-Host "  [WARN] 找不到 $name —— 对应功能会被禁用"
  }
}

# ---------------------------------------------------------------------------
# 完成
# ---------------------------------------------------------------------------
$total = (Get-ChildItem $vLib | Measure-Object Length -Sum).Sum
Write-Host ""
Write-Host "=================================================="
Write-Host " vendor/ 生成完毕"
Write-Host "   include : $vInc"
Write-Host "   lib     : $vLib  ($([int]($total/1KB)) KB)"
Write-Host "=================================================="
Write-Host " 现在可以直接离线构建："
Write-Host "   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release"
Write-Host "   cmake --build build"
