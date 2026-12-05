$ErrorActionPreference = 'Stop'
Get-ChildItem 'include\mws\*.hpp' | ForEach-Object {
    $n = (Get-Content $_.FullName | Measure-Object -Line).Lines
    '{0,6}  {1}' -f $n, $_.Name
}
