#!/usr/bin/env pwsh
# ===========================================================================
# tools/run_asan.ps1 —— 跑 ASan/UBSan 配置下能编出来的测试
#
# 配套 build_asan.ps1。
#
# 为什么单独一个脚本：
#   build_asan.ps1 里整包构建会因为「依赖 C++26 反射的测试」失败而中断，
#   但那些失败是**预期之内**的（平台限制，见 build_asan.ps1 头部说明）。
#   这个脚本改成「逐个目标构建 + 逐个运行」——
#   编得出来的就跑，跑不了的就跳过，最后汇总。
#
# 用法：
#     powershell -ExecutionPolicy Bypass -File tools/run_asan.ps1
# ===========================================================================
param(
    [string]$BuildDir = 'build/asan2'
)

$ErrorActionPreference = 'Continue'

$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$buildPath = Join-Path $root $BuildDir
if (-not (Test-Path $buildPath)) {
    Write-Host "构建目录不存在: $buildPath" -ForegroundColor Red
    Write-Host '先跑 tools/build_asan.ps1' -ForegroundColor Yellow
    exit 1
}

# ---- 列出所有测试目标 ----
$allTests = @()
$inTestBlock = $false
foreach ($line in Get-Content (Join-Path $root 'CMakeLists.txt')) {
    if ($line -match 'mws_add_test\(\s*(\w+)') {
        $allTests += $Matches[1]
    }
}

Write-Host ''
Write-Host "目标测试数: $($allTests.Count)" -ForegroundColor Cyan
Write-Host ''

$pass = 0
$fail = 0
$skip = 0
$failedNames = @()
$skippedNames = @()

foreach ($t in $allTests) {
    # ---- 构建 ----
    $buildOut = & cmake --build $buildPath --target $t 2>&1
    if ($LASTEXITCODE -ne 0) {
        # 判���是「依赖反射」还是「真错误」
        $isReflection = ($buildOut -join "`n") -match '无法序列化为 JSON|无法从 JSON 反序列化|member_array'
        if ($isReflection) {
            $skip++
            $skippedNames += $t
            Write-Host ("  SKIP {0}  （依赖 C++26 反射，平台限制）" -f $t) -ForegroundColor DarkGray
        } else {
            $fail++
            $failedNames += $t
            Write-Host ("  BUILD-FAIL {0}" -f $t) -ForegroundColor Red
            $buildOut | Select-String -Pattern 'error' | Select-Object -First 4 |
                ForEach-Object { Write-Host "      $_" -ForegroundColor Red }
        }
        continue
    }

    $exe = Join-Path $buildPath "$t.exe"
    if (-not (Test-Path $exe)) {
        $skip++
        $skippedNames += $t
        continue
    }

    # ---- 运行 ----
    $runOut = & $exe 2>&1
    $code = $LASTEXITCODE
    $text = $runOut -join "`n"

    # ASan / UBSan / LSan 的报错特征
    $hasSan = $text -match 'AddressSanitizer|LeakSanitizer|runtime error:|SUMMARY: .*Sanitizer'
    $hasFail = $text -match '\[FAIL\]'

    if ($code -eq 0 -and -not $hasSan -and -not $hasFail) {
        $pass++
        Write-Host ("  PASS {0}" -f $t) -ForegroundColor Green
    } else {
        $fail++
        $failedNames += $t
        Write-Host ("  FAIL {0}  (exit={1})" -f $t, $code) -ForegroundColor Red
        if ($hasSan) {
            $runOut | Select-String -Pattern 'AddressSanitizer|LeakSanitizer|runtime error:|SUMMARY' |
                Select-Object -First 8 | ForEach-Object { Write-Host "      $_" -ForegroundColor Red }
        }
        if ($hasFail) {
            $runOut | Select-String -Pattern '\[FAIL\]' | Select-Object -First 5 |
                ForEach-Object { Write-Host "      $_" -ForegroundColor Red }
        }
    }
}

Write-Host ''
Write-Host '=========================================================' -ForegroundColor Cyan
Write-Host (" ASan/UBSan 结果: 通过={0}  失败={1}  跳过(需反射)={2}" -f $pass, $fail, $skip) -ForegroundColor Cyan
Write-Host '=========================================================' -ForegroundColor Cyan

if ($failedNames.Count -gt 0) {
    Write-Host " 失败: $($failedNames -join ', ')" -ForegroundColor Red
}
Write-Host " 跳过: $($skippedNames -join ', ')" -ForegroundColor DarkGray
Write-Host ''

if ($fail -gt 0) { exit 1 }
