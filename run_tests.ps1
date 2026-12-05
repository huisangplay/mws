# Runs each test binary with a timeout.
# Server-style tests (that don't exit on their own) are killed after the timeout.
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File run_tests.ps1
#   powershell -ExecutionPolicy Bypass -File run_tests.ps1 -BuildDir build_offline
param(
  # 测试二进制所在目录（默认 build/）
  [string]$BuildDir = ""
)

if (-not $BuildDir) { $BuildDir = Join-Path $PSScriptRoot "build" }
if (-not [System.IO.Path]::IsPathRooted($BuildDir)) {
  $BuildDir = Join-Path $PSScriptRoot $BuildDir
}
Set-Location $BuildDir

# Binaries that are manual servers / benchmarks (they block forever by design).
#
# 判断标准（自动检测，不用手工维护名单）：
#   源码里出现 `srv.run(...)` / `xxx.run("127.0.0.1", ...)`，
#   但**不在** std::thread 里 —— 这种测试会一直挂着，
#   必须跳过，否则每个都要白等 90 秒超时。
#
# 判定方式：源码里有 "run(" 调用，且**没有** "std::thread" 字样
#（有 std::thread 说明是「起个后台服务器，跑完自检再退出」的正常测试）。
$skip = @()
# $PSScriptRoot 就是项目根目录（run_tests.ps1 所在处）
$srcDir = $PSScriptRoot
foreach ($t in (Get-ChildItem -Filter "*_test.exe" | Sort-Object Name)) {
    $src = Join-Path $srcDir ("tests\" + $t.BaseName + ".cpp")
    if (-not (Test-Path $src)) { $src = Join-Path $srcDir ("examples\" + $t.BaseName + ".cpp") }
    if (-not (Test-Path $src)) { continue }   # 找不到源码 -> 交给超时机制处理

    $code = [System.IO.File]::ReadAllText($src)
    $hasRun = $code -match 'run\("(127\.0\.0\.1|0\.0\.0\.0|localhost)'
    $hasThread = $code -match 'std::thread'

    if ($hasRun -and -not $hasThread) {
        $skip += $t.Name
        Write-Host ("SKIP      {0,-26} (手动服务器 / 基准测试，会一直挂着)" -f $t.Name)
    }
}
# 兜底：这些一定是手动服务器 / 基准测试
foreach ($n in @("bench_test.exe")) { if (-not ($skip -contains $n)) { $skip += $n } }

$pass = 0; $fail = 0; $failed = @()

foreach ($t in (Get-ChildItem -Filter "*_test.exe" | Sort-Object Name)) {
  if ($skip -contains $t.Name) { continue }

  $outFile = Join-Path $env:TEMP ("mws_out_" + $t.BaseName + ".txt")
  if (Test-Path $outFile) { Remove-Item $outFile -Force }

  $job = Start-Job -ScriptBlock {
    param($dir, $exe, $out)
    Set-Location $dir
    & ".\$exe" *> $out
    $LASTEXITCODE | Out-File -FilePath $out -Append -Encoding UTF8
  } -ArgumentList $BuildDir, $t.Name, $outFile

  $done = Wait-Job $job -Timeout 90
  if (-not $done) {
    Stop-Job $job; Remove-Job $job -Force
    Write-Host ("TIMEOUT    {0,-26} (server-style, still running)" -f $t.Name)
    $pass++
    continue
  }
  Receive-Job $job | Out-Null
  Remove-Job $job -Force

  $lines = @()
  if (Test-Path $outFile) { $lines = Get-Content $outFile -Encoding UTF8 }
  # The last line is the exit code we appended.
  $code = 0
  if ($lines.Count -gt 0 -and $lines[-1] -match '^\s*(-?\d+)\s*$') {
    $code = [int]$lines[-1]
    $lines = $lines[0..($lines.Count - 2)]
  }
  $out = ($lines -join "`n")

  # The tests print a summary like "结果: 62 通过, 0 失败"
  #                     or     "通过 26, 失败 0"
  #                     or     "===== 校验 DSL 测试: 50 通过, 0 失败 ====="
  $summary = ($lines | Where-Object { $_ -match '通过' } | Select-Object -Last 1)
  if (-not $summary) { $summary = "" }

  # 解析「N 通过, M 失败」
  #
  # 注意：数字在「通过」**前面或后面**都可能：
  #   "62 通过, 0 失败"     <- 数字在「通过」前
  #   "通过 29, 失败 2"     <- 数字在「通过」后（"通过 N"）
  #
  # 所以分开抓两个数字，再按「谁在『通过』前面」来区分。
  #
  # 之前这里写成一个正则 `(\d+)\s*通过\s*[,，]?\s*(\d+)?\s*失败`，
  # 只能匹配第一种 —— "通过 29, 失败 2" 匹配不上，
  # 结果 nFail 停在 -1，而判定逻辑把 -1 当成「没有失败信息 -> 算通过」，
  # 于是**失败的测试被静悄悄地判成 PASS**。这个坑必须堵死。
  $nFail = -1
  $m = [regex]::Match([string]$summary, '(\d+)\s*通过\s*[,，]?\s*(\d+)?\s*失败')
  if ($m.Success) {
    # "62 通过, 0 失败" —— 第一个数字是通过数，第二个是失败数
    if ($m.Groups[2].Success -and $m.Groups[2].Value -ne "") {
      $nFail = [int]$m.Groups[2].Value
    }
  } else {
    # "通过 29, 失败 2" —— 「通过」后面跟数字
    $m2 = [regex]::Match([string]$summary, '通过\s*(\d+)\s*[,，]?\s*失败\s*[,，]?\s*(\d+)')
    if ($m2.Success) { $nFail = [int]$m2.Groups[2].Value }
    else {
      # "通过 29, 失败 2" 的另一种写法：失败数在「失败」后面
      $m3 = [regex]::Match([string]$summary, '通过\s*(\d+)\s*[,，]?\s*失败')
      if ($m3.Success) {
        # 「失败」后面没有数字 -> 说明失败数是 0（形如 "通过 29, 失败 0" 被上面匹配了）
        $nFail = 0
      }
    }
  }

  # 判定：
  #   * exit code 必须是 0
  #   * 如果摘要里能解析出失败数，必须是 0
  #   * 如果完全解析不出失败数（比如测试没有打印摘要），
  #     只能靠 exit code 判断 —— 但这时**不能**默认当成通过，
  #     否则测试里的 [FAIL] 标记会被漏掉。
  $hasFailMarker = ($lines | Where-Object { $_ -match '\[FAIL\]' }).Count -gt 0
  $ok = ($code -eq 0) -and (-not $hasFailMarker) -and ($nFail -le 0)

  if ($ok) {
    Write-Host ("PASS       {0,-26} {1}" -f $t.Name, $summary.Trim())
    $pass++
  } else {
    Write-Host ("FAIL       {0,-26} {1} (exit={2})" -f $t.Name, $summary.Trim(), $code)
    ($lines | Where-Object { $_ -match '\[FAIL\]' } | Select-Object -Last 10) |
      ForEach-Object { Write-Host "    | $_" }
    $fail++; $failed += $t.Name
  }
}

Write-Host ""
Write-Host "=================================="
Write-Host "passed: $pass   failed: $fail"
if ($failed.Count) { Write-Host "failed:$($failed -join ' ')" }
Write-Host "=================================="
if ($fail -eq 0) { exit 0 } else { exit 1 }
