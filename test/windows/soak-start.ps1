# soak-start.ps1：以 SYSTEM、普通优先级（4；默认的 7 会降低 I/O 优先级，压低磁盘负载）
# （重新）注册 rk3588-its-shim-doorbell-soak 任务并启动它。
param([int]$Minutes = 60)
$ErrorActionPreference = 'Stop'
if ($Minutes -le 0) { throw '-Minutes must be > 0' }
if (Get-ScheduledTask -TaskName rk3588-its-shim-doorbell-soak -ErrorAction SilentlyContinue) {
  Stop-ScheduledTask rk3588-its-shim-doorbell-soak
  Unregister-ScheduledTask rk3588-its-shim-doorbell-soak -Confirm:$false
}
$a = New-ScheduledTaskAction -Execute (Get-Command pwsh).Source -Argument "-NoProfile -File `"$(Join-Path $PSScriptRoot 'soak.ps1')`" -Minutes $Minutes"
$s = New-ScheduledTaskSettingsSet -Priority 4 -ExecutionTimeLimit (New-TimeSpan -Minutes ($Minutes + 30))
$p = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
Register-ScheduledTask -TaskName rk3588-its-shim-doorbell-soak -Action $a -Settings $s -Principal $p | Out-Null
Start-ScheduledTask rk3588-its-shim-doorbell-soak
Start-Sleep 2
$t = Get-ScheduledTask rk3588-its-shim-doorbell-soak
'task {0} priority={1} limit={2}' -f $t.State, $t.Settings.Priority, $t.Settings.ExecutionTimeLimit
