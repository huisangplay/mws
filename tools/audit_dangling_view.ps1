#!/usr/bin/env pwsh
# ===========================================================================
# tools/audit_dangling_view.ps1 —— 扫描「返回悬垂 string_view」的函数
#
# 背景：
#   content_type_param() / content_type_charset() / content_type_boundary()
#   这三个函数原本返回 string_view，但内部某些路径需要**分配**
#   （quoted-string 去转义），于是返回了指向**局部 std::string** 的 view。
#   函数返回后那个 string 立刻析构 -> view 悬垂 -> UB。
#
#   GCC 优化下「看起来正常」，Clang+ASan 下会读到垃圾。
#
# 这个脚本用同样的模式扫全库，防止以后再犯。
#
# 判定模式：
#   函数签名返回 std::string_view，
#   且函数体里有 `return <某个返回 std::string 的函数>(...)`。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File tools/audit_dangling_view.ps1
# ===========================================================================
param(
    [string]$IncludeDir = 'include/mws'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

# ---- 1. 先找出所有「返回 std::string」的函数名 ----
$stringReturning = @{}
$files = Get-ChildItem $IncludeDir -Filter '*.hpp' -Recurse -File

foreach ($f in $files) {
    $lines = Get-Content $f.FullName
    for ($i = 0; $i -lt $lines.Count; $i++) {
        # 匹配 `... std::string func_name(...)`
        if ($lines[$i] -match '^\s*(?:inline\s+)?(?:static\s+)?std::string\s+(\w+)\s*\(') {
            $stringReturning[$Matches[1]] = $true
        }
    }
}

Write-Host ''
Write-Host "扫描目录: $IncludeDir" -ForegroundColor Cyan
Write-Host "返回 std::string 的函数: $($stringReturning.Count) 个" -ForegroundColor DarkGray
Write-Host ''

# ---- 2. 找出返回 string_view 且转发给这些函数的 ----
$issues = @()

foreach ($f in $files) {
    $lines = Get-Content $f.FullName
    for ($i = 0; $i -lt $lines.Count; $i++) {
        $line = $lines[$i]

        # 只看函数**签名**行返回 string_view 的
        if ($line -notmatch 'std::string_view\s+(\w+)\s*\(') { continue }
        $fnName = $Matches[1]

        # 往上看 12 行拿到完整签名（签名可能跨行）
        $sig = ''
        for ($k = [Math]::Max(0, $i - 6); $k -le $i; $k++) { $sig += $lines[$k] + ' ' }
        # 往下看 4 行拿到返回值部分
        $head = ''
        for ($k = $i; $k -lt [Math]::Min($lines.Count, $i + 5); $k++) { $head += $lines[$k] + ' ' }

        # 关键判定：函数体里有没有 `return <返回string的函数>(`
        # 用一个粗略的「到下一个空行为止」当作函数体
        $body = $head
        for ($k = $i + 1; $k -lt [Math]::Min($lines.Count, $i + 40); $k++) {
            if ($lines[$k] -match '^\s*\}\s*$') { break }
            $body += $lines[$k] + ' '
        }

        foreach ($name in $stringReturning.Keys) {
            if ($body -match ('return\s+' + [regex]::Escape($name) + '\s*\(')) {
                $issues += [pscustomobject]@{
                    File = $f.FullName.Replace("$root\", '')
                    Line = $i + 1
                    Func = $fnName
                    Calls = $name
                }
            }
        }
    }
}

if ($issues.Count -eq 0) {
    Write-Host '✅ 没有发现「返回 string_view 但转发给返回 string 的函数」' -ForegroundColor Green
    exit 0
}

Write-Host '❌ 发现可疑的悬垂 view：' -ForegroundColor Red
Write-Host ''
foreach ($it in $issues) {
    Write-Host ("   {0}:{1}" -f $it.File, $it.Line) -ForegroundColor Red
    Write-Host ("      {0}() 返回 string_view，但 return {1}(...)" -f $it.Func, $it.Calls) -ForegroundColor Red
    Write-Host '      -> 悬垂！必须让外层也返回 std::string' -ForegroundColor DarkRed
    Write-Host ''
}
exit 1
