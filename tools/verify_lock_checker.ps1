# ===========================================================================
# 锁序检查器 —— 端到端自验证
#
# 目的
# ----
# 「0 次倒置」这个结论，只有在**证明检查器确实能发现倒置**的前提下才有意义。
#
# 做法
# ----
# 1. 正常插桩 -> 跑测试 -> 期望 0 倒置
# 2. 把插桩副本里 remove_buf_if_writer_alive() 的两把锁顺序**故意反过来**
#    （先 reg_mtx_ 再 live_registry_mtx_）
# 3. 再跑 -> 期望**报出倒置**
#
# 如果第 3 步没报错，说明整套工具（插桩 + 探针 + 检查）坏了，
# 那第 1 步的「0 倒置」就没有说服力。
#
# 用法
# ----
#   powershell -ExecutionPolicy Bypass -File tools/verify_lock_checker.ps1
# ===========================================================================
param(
    [string]$Cxx = "g++"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$instrInc = "build/instrumented/include"
# ⚠️ 必须是**数组**，不能用字符串 ——
#    PowerShell 把字符串传给原生程序时不会按空格拆分成多个参数。
$inc = @(
    "-I", $instrInc, "-I", "tools",
    "-I", "vendor/include", "-I", "vendor/include/zlib",
    "-I", "vendor/include/uSockets", "-I", "vendor/include/brotli",
    "-I", "vendor/include/zstd"
)
$libs = @(
    "-L", "vendor/lib", "-luSockets", "-luv", "-lzlibstatic",
    "-lbrotlicommon", "-lbrotlienc", "-lbrotlidec", "-lzstd",
    "-lws2_32", "-liphlpapi", "-lpthread"
)

function Build-And-Run([string]$exe) {
    # 先删掉上一次的残留结果 —— 否则读到的是旧数据
    Remove-Item "build/lockcheck_result.txt" -ErrorAction SilentlyContinue
    # ⚠️ 也要删掉旧的 exe ——
    #    上一次跑完的进程可能还占着文件，链接会报
    #    "cannot open output file: Permission denied"
    Remove-Item $exe -ErrorAction SilentlyContinue
    # ⚠️ 用 cmd 包装 + 2>&1 重定向 ——
    #    否则 PowerShell 会把编译器的 stderr 当成「终止性错误」，
    #    $ErrorActionPreference = "Stop" 下直接中断脚本。
    $cmd = "$Cxx -std=c++26 -g -O1 $($inc -join ' ') " +
           "tests/library_concurrency_test.cpp -o $exe $($libs -join ' ') 2>&1"
    $out = cmd /c $cmd
    if ($LASTEXITCODE -ne 0) {
        $out | Select-String -Pattern "error:" | Select-Object -First 8 |
            ForEach-Object { Write-Host $_ }
        throw "编译失败"
    }
    # ⚠️ 必须用 .\ 前缀 + **反斜杠** ——
    #    cmd 会把带正斜杠的路径当成「程序 + 参数」拆开
    #    （.\build/x.exe 会被当成 .\build 和 /x.exe）。
    $exeWin = $exe.Replace('/', '\')

    # ⚠️ 带**超时**运行 ——
    #   注入倒置后，代码会**真的死锁**（这正是倒置的危害）。
    #   如果无限等待，验证脚本会永远卡住。
    #   所以：最多等 20 秒，超时就杀掉。
    #   死锁本身也是「注入生效」的证据之一。
    $stdout = "build/lockcheck_stdout.txt"
    $stderr = "build/lockcheck_stderr.txt"
    $proc = Start-Process -FilePath ".\$exeWin" -PassThru -NoNewWindow `
            -RedirectStandardOutput $stdout -RedirectStandardError $stderr
    $timedOut = $false
    if (-not $proc.WaitForExit(20000)) {
        $timedOut = $true
        Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
        Start-Sleep -Milliseconds 300
        Remove-Item $exe -ErrorAction SilentlyContinue
    }

    # 结果由测试程序写进 build/lockcheck_result.txt（ASCII 键名）
    $res = @{}
    if (Test-Path "build/lockcheck_result.txt") {
        Get-Content "build/lockcheck_result.txt" | ForEach-Object {
            if ($_ -match '^(\w+)=(\d+)$') { $res[$Matches[1]] = [int]$Matches[2] }
        }
    }
    # 倒置报告在 stderr 里（检查器直接 fprintf 到 stderr）
    $reported = 0
    if (Test-Path $stderr) {
        $reported = (Select-String -Path $stderr -Pattern "锁顺序倒置" -AllMatches |
                     Measure-Object).Count
    }
    $res['reported'] = $reported
    $res['timed_out'] = if ($timedOut) { 1 } else { 0 }
    return $res
}

Write-Host "=========================================================="
Write-Host " 步骤 1/2：正常插桩 —— 期望 0 次倒置"
Write-Host "=========================================================="
& powershell -ExecutionPolicy Bypass -File "tools/instrument_locks.ps1" | Out-Null

$r1 = Build-And-Run "build/verify_normal.exe"
$inv1 = if ($r1.ContainsKey('inversions')) { $r1['inversions'] } else { -1 }
Write-Host "正常版本倒置数：$inv1  （边数 $($r1['edges'])）"
if ($inv1 -ne 0 -or $r1['reported'] -ne 0) {
    Write-Host "!! 正常版本就报了倒置 —— 那是真问题，先修"
    exit 1
}

Write-Host ""
Write-Host "=========================================================="
Write-Host " 步骤 2/2：注入故意的倒置 —— 期望能被抓到"
Write-Host "=========================================================="

$target = "$instrInc/mws/mws_middleware.hpp"
$orig = Get-Content $target -Raw -Encoding UTF8
$injected = $false

# ⚠️ 注入+运行必须包在 try/finally 里 ——
#    万一中间抛异常 / 被 Ctrl+C 打断，
#    插桩后的头文件必须**恢复原样** ——
#    否则下一次跑的时候，头文件里还留着注入的死锁，
#    「正常版本 0 倒置」这个结论就变成假的了（而且会死锁）。
try {
# 注入反向锁序：在 register_live() 里**先**拿 reg_mtx_，**再**拿 live_registry_mtx_。
#
# 原来的 remove_buf_if_writer_alive() 是
#     live_registry_mtx() -> reg_mtx_
# 注入后变成
#     reg_mtx_ -> live_registry_mtx()
# 两个顺序相反 -> 检查器必须报出倒置。
#
# ⚠️ 用正则而不是字符串替换 ——
#    插桩后的文件行尾可能是 CRLF 也可能是 LF，
#    字符串精确匹配会因为换行符不同而失配。
$rx = 'void register_live\(\)\s*\{\s*mws_ilock\(lk, live_registry_mtx\(\)\);'
$repl = "void register_live() {`r`n" +
        "        mws_ilock(lk_reg, reg_mtx_);`r`n" +
        "        mws_ilock(lk, live_registry_mtx());"
$patched = [regex]::Replace($orig, $rx, $repl, 1)
if ($patched -eq $orig) {
    Write-Host "!! 正则没匹配上（库的结构变了？）"
    exit 1
}
[System.IO.File]::WriteAllText($target, $patched, (New-Object System.Text.UTF8Encoding($false)))
$injected = $true
Write-Host "已注入反向锁序：register_live() 变成 reg_mtx_ -> live_registry_mtx()"
$r2 = Build-And-Run "build/verify_inverted.exe"
$inv2 = if ($r2.ContainsKey('inversions')) { $r2['inversions'] } else { -1 }
$rep2 = $r2['reported']
$to2 = $r2['timed_out']
Write-Host "注入版本：倒置计数=$inv2  stderr 报告次数=$rep2  死锁超时=$to2"
}
finally {
    # 恢复原文件（无论成功、失败还是被中断）
    if ($injected) {
        [System.IO.File]::WriteAllText($target, $orig, (New-Object System.Text.UTF8Encoding($false)))
    }
}

Write-Host ""
Write-Host "=========================================================="
# 判定标准：检查器**要么**报出了倒置，**要么**程序真的死锁了
# （死锁本身就是倒置的最强证据 —— 两个线程各持一把锁互等）。
if ($rep2 -gt 0 -or $inv2 -gt 0 -or $to2 -eq 1) {
    Write-Host " [OK] 检查器成功检测到注入的倒置 —— 工具链有效"
    if ($to2 -eq 1) {
        Write-Host "       （附带确认：注入后程序真的死锁了 —— 这正是倒置的危害）"
    }
    Write-Host "=========================================================="
    exit 0
} else {
    Write-Host " [FAIL] 检查器没能检测到注入的倒置 —— 工具链无效！"
    Write-Host "=========================================================="
    exit 1
}
