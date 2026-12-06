# ===========================================================================
# 构建时插桩：把库里的 std::lock_guard<std::mutex> / std::unique_lock<std::mutex>
#              换成「可被锁序检查器追踪」的形式。
#
# 为什么用「构建时副本」而不是直接改库源码
# ----------------------------------------
# 插桩是**测试专用**的，不应该污染发布出去的库。
# 这个脚本在 build/ 下生成一份带插桩的副本，
# 编译测试时用 -I 指向它，库本身保持干净。
#
# 用法
# ----
#   powershell -File tools/instrument_locks.ps1
#   # 生成 build/instrumented/include/mws/*.hpp
# ===========================================================================
param(
    [string]$SrcDir = "include",
    [string]$DstDir = "build/instrumented/include"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$src = Join-Path $root $SrcDir
$dst = Join-Path $root $DstDir

Write-Host "源目录: $src"
Write-Host "目标目录: $dst"

if (Test-Path $dst) {
    Remove-Item $dst -Recurse -Force
}
New-Item -ItemType Directory -Path $dst -Force | Out-Null

# ---- 插桩支持代码（插入到每个头文件顶部）----
$Prologue = @'
// ===========================================================================
// [构建时插桩] 锁序检查支持 —— 由 tools/instrument_locks.ps1 自动生成
// ===========================================================================
//
// ⚠️ 这里**故意不加 include guard** ——
//    每个头文件都会插入这一段，如果加了 guard，
//    第一个被包含的文件就把宏定义好了，
//    后面的文件全部拿不到 mws_ilock / mws_iunique 宏。
#include <mutex>
#include <string>
#include "mws_lock_probe.hpp"

// ---- 插桩辅助宏 ----
//
// lock_guard：直接换成 Guard（RAII，锁的类型没变）
//
// ⚠️ name_lock 用 #M 把「锁的表达式」字符串化，
//    这样报告里能看出是哪两把锁倒置
//    （比如 "live_registry_mtx()" -> "live->reg_mtx_"）。
#define mws_ilock(VAR, M) \
    ::mws_probe::Guard<std::mutex> VAR(M); \
    ::mws_probe::name_lock(&M, #M)

// unique_lock：**保持原类型**（condition_variable 需要 unique_lock<std::mutex>），
//              只在构造后 / 析构前插记录语句。
//              用一个小 RAII 包装来保证「解锁时也能记录」。
#define mws_iunique(VAR, M) \
    std::unique_lock<std::mutex> VAR(M); \
    ::mws_probe::name_lock(&M, #M); \
    ::mws_probe::UniqueTracker VAR##_tracker(&M)

'@

# ---- 正则规则 ----
#
# std::lock_guard<std::mutex> lk(m);   ->  mws_ilock(lk, m);
# std::unique_lock<std::mutex> lk(m);   ->  mws_iunique(lk, m);
#
# ⚠️ 必须保留**原来的变量名** ——
#    库里很多地方在加锁之后还会用这个变量
#    （lk.unlock() / lk.lock() / lk 传给别的函数）。
#
# ⚠️ 锁的表达式里**可能含函数调用**，比如：
#      live_registry_mtx()      ->  静态函数返回的 mutex
#      live->reg_mtx_           ->  成员 mutex
#      shard.mtx                ->  结构体成员
#    所以参数模式不能排除括号 ——
#    但要排除逗号（多参数的情况单独处理）。
#
# ⚠️ unique_lock 有两种形式：
#      std::unique_lock<std::mutex> lk(m);              -> mws_iunique(lk, m);
#      std::unique_lock<std::mutex> lk(m, std::defer_lock); -> 保留 defer_lock
#    后者如果丢掉 defer_lock，语义就变了（变成立即加锁），
#    可能引入死锁。所以要单独处理。
$rules = @(
    @{ Pattern = 'std::lock_guard<std::mutex>\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(\s*([^,;]+?)\s*\)\s*;'
       Replace = 'mws_ilock($1, $2);' },
    @{ Pattern = 'std::unique_lock<std::mutex>\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(\s*([^,;]+?)\s*,\s*std::defer_lock\s*\)\s*;'
       Replace = 'std::unique_lock<std::mutex> $1($2, std::defer_lock); ::mws_probe::name_lock(&$2, #M); ::mws_probe::UniqueTracker $1##_tracker(&$2);' },
    @{ Pattern = 'std::unique_lock<std::mutex>\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(\s*([^,;]+?)\s*\)\s*;'
       Replace = 'mws_iunique($1, $2);' }
)

$totalFiles = 0
$totalHits = 0

Get-ChildItem -Path $src -Recurse -Include *.hpp, *.h | ForEach-Object {
    $file = $_
    $rel = $file.FullName.Substring($src.Length).TrimStart('\', '/')
    $target = Join-Path $dst $rel
    $targetDir = Split-Path -Parent $target
    if (-not (Test-Path $targetDir)) {
        New-Item -ItemType Directory -Path $targetDir -Force | Out-Null
    }

    $text = Get-Content $file.FullName -Raw -Encoding UTF8

    # 在第一个「行首的」#include 之前插入插桩头。
    #
    # ⚠️ 必须跳过**注释里**的 #include ——
    #    很多头文件的开头说明里有这样的注释：
    #        //   * 单文件 header-only，用户只需 #include "mws.hpp"
    #    如果按「第一个 #include 出现的位置」插入，
    #    就会把注释里的文本变成真正的 include -> 无限递归。
    #
    # ⚠️ 用「按行处理」而不是「按字符偏移」——
    #    文件可能是 CRLF 也可能是 LF，
    #    按字符算偏移会算错行尾长度，把插桩点切到半行中间。
    $lines = [System.Collections.Generic.List[string]]@(
        (Get-Content $file.FullName -Encoding UTF8)
    )
    $insertLine = -1
    for ($i = 0; $i -lt $lines.Count; $i++) {
        if ($lines[$i] -match '^\s*#\s*include') {
            $insertLine = $i
            break
        }
    }

    # ---- 规则替换在**行数组**上做（避免 CRLF/LF 混用导致偏移错乱）----
    #
    # ⚠️ 必须在插入 prologue **之前**做 ——
    #    否则规则会匹配到 prologue 里自己的宏定义，
    #    把 `#define mws_iunique(VAR, M) mws_iunique(VAR, M); ...`
    #    变成**自我递归的宏** -> 编译期无限展开。
    $hits = 0
    for ($i = 0; $i -lt $lines.Count; $i++) {
        $line = $lines[$i]
        foreach ($r in $rules) {
            if ($line -match $r.Pattern) {
                $m = [regex]::Matches($line, $r.Pattern)
                $hits += $m.Count
                $line = [regex]::Replace($line, $r.Pattern, $r.Replace)
            }
        }
        $lines[$i] = $line
    }

    # ---- 现在才插入 prologue ----
    $prologueLines = [System.Collections.Generic.List[string]]@(
        ($Prologue -split "`r?`n")
    )
    if ($insertLine -ge 0) {
        $lines.InsertRange($insertLine, $prologueLines)
    } else {
        $lines.InsertRange(0, $prologueLines)
    }

    [System.IO.File]::WriteAllLines(
        $target, $lines, (New-Object System.Text.UTF8Encoding($false)))

    if ($hits -gt 0) {
        Write-Host ("  {0,-32} {1} 处" -f $rel, $hits)
        $totalFiles++
        $totalHits += $hits
    }
}

Write-Host ""
Write-Host "插桩完成：$totalFiles 个文件，共 $totalHits 处"
Write-Host "输出目录：$dst"
