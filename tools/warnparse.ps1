# 解析 gcc 警告日志，输出「唯一」的问题位置（去重头文件重复包含）。
#
# 用法:
#   .\tools\warnparse.ps1 <logfile> [-Type -Wxxx] [-Ctx N]
param(
    [Parameter(Mandatory = $true)][string]$LogFile,
    [string]$Type = '',
    [int]$Ctx = 0
)

$re = '^(?<file>[A-Za-z]:[\\/].*?):(?<line>\d+):(?<col>\d+):\s*warning:\s*(?<msg>.*?)(?:\s*\[(?<type>-W[a-z-]+)\])?$'

$sites = @{}

foreach ($raw in Get-Content -LiteralPath $LogFile -ErrorAction SilentlyContinue) {
    $m = [regex]::Match($raw, $re)
    if (-not $m.Success) { continue }
    $f  = $m.Groups['file'].Value.Replace('\', '/')
    $ln = [int]$m.Groups['line'].Value
    $cl = [int]$m.Groups['col'].Value
    $t  = $m.Groups['type'].Value
    if (-not $t) { $t = '(none)' }
    $msg = $m.Groups['msg'].Value
    $key = "$t|$f|$ln|$cl"
    if (-not $sites.ContainsKey($key)) {
        $sites[$key] = [PSCustomObject]@{ Type = $t; File = $f; Line = $ln; Col = $cl; Msg = $msg }
    }
}

$sel = $sites.Values
if ($Type) { $sel = $sel | Where-Object { $_.Type -like "*$Type*" } }

$total = @($sel).Count
foreach ($g in ($sel | Group-Object Type | Sort-Object Name)) {
    Write-Host ""
    Write-Host "=== $($g.Name)  ($($g.Count) unique sites) ===" -ForegroundColor Cyan
    foreach ($fg in ($g.Group | Group-Object File | Sort-Object Name)) {
        Write-Host ""
        Write-Host "-- $($fg.Name) --" -ForegroundColor Yellow
        foreach ($s in ($fg.Group | Sort-Object Line, Col)) {
            Write-Host ("  {0}:{1}  {2}" -f $s.Line, $s.Col, $s.Msg)
            if ($Ctx -gt 0) {
                $lines = Get-Content -LiteralPath $s.File -ErrorAction SilentlyContinue
                if ($lines) {
                    $lo = [Math]::Max(0, $s.Line - 1 - $Ctx)
                    $hi = [Math]::Min($lines.Count - 1, $s.Line - 1 + $Ctx)
                    for ($k = $lo; $k -le $hi; $k++) {
                        $mark = if ($k -eq $s.Line - 1) { '>>' } else { '  ' }
                        Write-Host ("      {0} {1}: {2}" -f $mark, ($k + 1), $lines[$k].TrimEnd())
                    }
                }
            }
        }
    }
}

Write-Host ""
Write-Host "TOTAL unique sites: $total" -ForegroundColor Green
