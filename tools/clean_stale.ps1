# 清理 build/ 目录下残留的测试进程
#
# 背景：测试进程崩溃/挂起时不会自动退出，会持有 .exe 的句柄，
#       导致下次链接报 "cannot open output file xxx.exe: Permission denied"。
#
# 用法：powershell -ExecutionPolicy Bypass -File tools\clean_stale.ps1

$root = Split-Path -Parent $PSScriptRoot
$buildDir = Join-Path $root "build"

if (-not (Test-Path $buildDir)) {
    Write-Host "build/ 不存在，无需清理"
    exit 0
}

$procs = Get-Process -ErrorAction SilentlyContinue |
    Where-Object {
        try { $_.Path -like "$buildDir*" } catch { $false }
    }

if (-not $procs) {
    Write-Host "没有残留进程 ✓"
    exit 0
}

# 循环清理：有些进程会互相拉起/守护，一次杀不干净
for ($i = 0; $i -lt 5; $i++) {
    $procs = Get-Process -ErrorAction SilentlyContinue |
        Where-Object {
            try { $_.Path -like "$buildDir*" } catch { $false }
        }
    if (-not $procs) { break }
    foreach ($p in $procs) {
        Write-Host "  结束 PID $($p.Id)  $($p.ProcessName)"
        Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
    }
    Start-Sleep -Milliseconds 500
}

$left = Get-Process -ErrorAction SilentlyContinue |
    Where-Object {
        try { $_.Path -like "$buildDir*" } catch { $false }
    }

if ($left) {
    Write-Host "⚠️ 仍有残留: $($left.ProcessName -join ', ')"
    exit 1
}
Write-Host "已清理 ✓"
