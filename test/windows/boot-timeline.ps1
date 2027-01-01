# boot-timeline.ps1：对最近的每次启动，从 System 日志中读取内核启动时刻（Kernel-General 12），
# 以及随后事件日志、网络连接与 sshd 的耗时，另列出前 10 分钟内服务控制管理器与 PnP 的错误。只读。
param([int]$Boots = 30)
$ErrorActionPreference = 'SilentlyContinue'
$starts = Get-WinEvent -FilterHashtable @{LogName='System'; ProviderName='Microsoft-Windows-Kernel-General'; Id=12} -MaxEvents $Boots |
          Sort-Object TimeCreated
foreach ($s in $starts) {
  $t0 = $s.TimeCreated
  $next = ($starts | Where-Object { $_.TimeCreated -gt $t0 } | Select-Object -First 1).TimeCreated
  if (-not $next) { $next = Get-Date }
  $end = @($next, $t0.AddMinutes(10)) | Sort-Object | Select-Object -First 1
  $ev = @(Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=$t0; EndTime=$end})
  function Delta($e) { if ($e) { '{0,5:N0}' -f ($e.TimeCreated - $t0).TotalSeconds } else { '    -' } }
  $log  = $ev | Where-Object { $_.ProviderName -eq 'EventLog' -and $_.Id -eq 6005 } | Select-Object -Last 1
  $link = $ev | Where-Object { $_.ProviderName -match 'rt68|rtcx|RTL|Realtek|e2f|NDIS' -or ($_.ProviderName -eq 'Microsoft-Windows-NDIS') } | Select-Object -Last 1
  $dhcp = $ev | Where-Object { $_.ProviderName -match 'Dhcp' } | Select-Object -Last 1
  $ssh  = $ev | Where-Object { $_.ProviderName -eq 'Service Control Manager' -and $_.Id -eq 7036 -and $_.Message -match 'OpenSSH SSH Server|sshd' } | Select-Object -Last 1
  $scm  = $ev | Where-Object { $_.ProviderName -eq 'Service Control Manager' -and $_.Level -le 3 } |
          ForEach-Object {
            $msg = (($_.Message -split "`n")[0] -replace '\s+', ' ').Trim()
            if ($msg.Length -gt 90) { $msg = $msg.Substring(0, 90) }
            '{0}@{1:N0}s:{2}' -f $_.Id, ($_.TimeCreated - $t0).TotalSeconds, $msg
          }
  $pnp  = $ev | Where-Object { $_.ProviderName -eq 'Microsoft-Windows-Kernel-PnP' -and $_.Level -le 3 } | Group-Object Id | ForEach-Object { 'PnP' + $_.Name + 'x' + $_.Count }
  $after = $null; $p = $t0; $max = 0; $at = $t0
  foreach ($e in ($ev | Sort-Object TimeCreated)) {
    $d = ($e.TimeCreated - $p).TotalSeconds
    if ($d -gt $max) { $max = $d; $at = $p; $after = $e }
    $p = $e.TimeCreated
  }
  $gap = if ($after) { 'gap {0:N0}s after {1:N0}s, ended by {2} {3}' -f $max, ($at - $t0).TotalSeconds, ($after.ProviderName -replace 'Microsoft-Windows-', ''), $after.Id } else { 'no events' }
  '{0}  log{1} link{2} dhcp{3} sshd{4} | {5} | {6} | {7}' -f $t0.ToString('MM-dd HH:mm:ss'), (Delta $log), (Delta $link), (Delta $dhcp), (Delta $ssh), $gap, ($pnp -join ' '), ($scm -join ' ; ')
}
