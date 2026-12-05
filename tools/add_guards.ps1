# ===========================================================================
# tools/add_guards.ps1 —— 给所有 mws/*.hpp 加 include guard
#
# 背景：
#   发布产物是「合并成一个」的单头文件，每个模块都包在
#   #ifndef MWS_MOD_XXX / #endif 里。
#
#   如果用户同时 include：
#     * 发布的 mws.hpp（合并版，带宏 guard）
#     * 源码树的某个 mws_xxx.hpp（拆分版，只有 #pragma once）
#
#   两边的公共代码会被定义两次 —— 报 "redefinition"。
#
#   为什么 #pragma once 救不了？
#     #pragma once 只看**文件路径**。发布版和源码树是**两个不同的文件**，
#     所以两个 #pragma once 都会生效，两份代码都会被编译进去。
#
# 修法：
#   给源码树的头文件也加上**同样的宏 guard**。
#   这样不管哪个先被 include，第二个都会因为宏已定义而跳过。
#
#   这个 guard 同时也是「发布脚本」的正确性前提 ——
#   tools/amalgamate.cmake 里的 _mws_read_header 会把
#   #pragma once 去掉、换成同一个宏 guard，保证两边语义一致。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File tools/add_guards.ps1
# ===========================================================================
param(
  # 只处理 include/mws/ 下的头文件（logger.hpp 由发布脚本单独处理）
  [string]$Dir = "include/mws"
)

$ErrorActionPreference = "Stop"
Set-Location (Join-Path $PSScriptRoot "..")

$utf8Bom = New-Object System.Text.UTF8Encoding($true)

foreach ($f in (Get-ChildItem "$Dir\*.hpp" | Sort-Object Name)) {
    $text = [System.IO.File]::ReadAllText($f.FullName)

    # 已经加过就跳过
    if ($text -match "#ifndef MWS_MOD_") {
        Write-Host "  [skip] $($f.Name) (已有 guard)"
        continue
    }

    # guard 名字：mws_str.hpp -> MWS_MOD_STR
    #               mws.hpp    -> MWS_MOD_MWS
    $base = [System.IO.Path]::GetFileNameWithoutExtension($f.Name)
    if ($base -eq "mws") {
        $guard = "MWS_MOD_MWS"
    } else {
        $guard = "MWS_MOD_" + ($base -replace '^mws_?', '').ToUpper()
    }

    # 1) 在 #pragma once 后面插入 #ifndef
    $nl = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $open = "#pragma once${nl}${nl}#ifndef $guard${nl}#define $guard${nl}"
    $text = $text.Replace("#pragma once${nl}", $open)

    # 2) 文件末尾加 #endif
    if (-not $text.EndsWith($nl)) { $text += $nl }
    $text += "${nl}#endif // $guard${nl}"

    [System.IO.File]::WriteAllText($f.FullName, $text, $utf8Bom)
    Write-Host "  [ok]   $($f.Name) -> $guard"
}

Write-Host ""
Write-Host "完成。源码树头文件和发布版单头文件现在可以同时 include。"
