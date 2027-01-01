#Requires -Version 7.0
# nvme-cpu-breakdown.ps1：只读。打印 NVMe 控制器的中断设置、空闲基线（8 秒），然后运行
# nvme-iops.ps1，同时采样每个核和每个进程的 CPU（Win32_PerfFormattedData_*，不受本地化影响）。
# 默认匹配首个 NVMe 控制器（PCI\CC_0108* / stornvme / rk3588nvme），可经 -HardwareIdPattern 指定 InstanceId 通配符。
param([long]$Affinity = 0xF0, [int]$Threads = 16, [int]$Seconds = 20, [string]$HardwareIdPattern = '')
$ErrorActionPreference = 'SilentlyContinue'
$d = Get-PnpDevice -PresentOnly | Where-Object {
  if ($HardwareIdPattern) {
    $_.InstanceId -like $HardwareIdPattern
  } else {
    $_.Class -eq 'SCSIAdapter' -and $_.InstanceId -like 'PCI\*' -and (
      $_.FriendlyName -like '*NVM*' -or
      ((Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_Service -ErrorAction SilentlyContinue).Data -in 'stornvme', 'rk3588nvme') -or
      ((Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_CompatibleIds -ErrorAction SilentlyContinue).Data -like 'PCI\CC_0108*')
    )
  }
} | Select-Object -First 1
if (-not $d) { Write-Error 'NVMe controller not found'; exit 1 }
$e = 'HKLM:\SYSTEM\CurrentControlSet\Enum\' + $d.InstanceId + '\Device Parameters\Interrupt Management'
$ap = Get-ItemProperty "$e\Affinity Policy"; $ms = Get-ItemProperty "$e\MessageSignaledInterruptProperties"
$irq = @(Get-CimInstance Win32_PnPAllocatedResource | Where-Object { $_.Dependent -match [regex]::Escape($d.InstanceId.Replace('\', '\\')) -and $_.Antecedent -match 'Win32_IRQResource' })
'NVMe {0} | MSISupported={1} | DevicePolicy={2} override={3} | irq resources {4} ({5} message-signaled)' -f $d.InstanceId, $ms.MSISupported, $ap.DevicePolicy,
  ($(if ($ap.AssignmentSetOverride) { ($ap.AssignmentSetOverride | ForEach-Object { '{0:x2}' -f $_ }) -join '' } else { '-' })), $irq.Count,
  @($irq | Where-Object { $_.Antecedent -match 'IRQNumber=(\d+)' -and [uint64]$Matches[1] -ge 2147483648 }).Count
function Sample-Total { Get-CimInstance Win32_PerfFormattedData_Counters_ProcessorInformation -Filter "Name='_Total'" }
$null = Sample-Total; Start-Sleep 1
$idle = 1..8 | ForEach-Object { Sample-Total; Start-Sleep 1 }
'idle: CPU {0:N1}%  interrupt {1:N2}%  DPC {2:N2}%  {3:N0} interrupts/s' -f ($idle | Measure-Object PercentProcessorTime -Average).Average,
  ($idle | Measure-Object PercentInterruptTime -Average).Average, ($idle | Measure-Object PercentDPCTime -Average).Average, ($idle | Measure-Object InterruptsPersec -Average).Average
$iops = Join-Path $PSScriptRoot 'nvme-iops.ps1'
$job = Start-ThreadJob -ArgumentList $Affinity, $Threads, $Seconds, $iops { param($a, $t, $s, $p) pwsh -NoProfile -File $p -Threads $t -Seconds $s -Affinity $a }
Start-Sleep 4
$cores = @(); $procs = @()
1..10 | ForEach-Object {
  $cores += Get-CimInstance Win32_PerfFormattedData_Counters_ProcessorInformation | Where-Object Name -notmatch '_Total'
  $procs += Get-CimInstance Win32_PerfFormattedData_PerfProc_Process | Where-Object { $_.Name -notin '_Total', 'Idle' -and $_.PercentProcessorTime -gt 0 }
  Start-Sleep 1
}
$job | Wait-Job | Receive-Job
$cores | Group-Object Name | Sort-Object Name | ForEach-Object {
  '  core {0,-4} interrupts/s {1,6:N0}  interrupt {2,4:N1}%  DPC {3,5:N1}%  CPU {4,3:N0}%' -f $_.Name, ($_.Group | Measure-Object InterruptsPersec -Average).Average,
    ($_.Group | Measure-Object PercentInterruptTime -Average).Average, ($_.Group | Measure-Object PercentDPCTime -Average).Average, ($_.Group | Measure-Object PercentProcessorTime -Average).Average
}
'  top processes (% of one core, averaged over 10 samples):'
$procs | Group-Object Name | ForEach-Object { [pscustomobject]@{ Name = $_.Name; Cpu = ($_.Group | Measure-Object PercentProcessorTime -Sum).Sum / 10 } } |
  Sort-Object Cpu -Descending | Select-Object -First 6 | ForEach-Object { '    {0,-28} {1,6:N1}%' -f $_.Name, $_.Cpu }
