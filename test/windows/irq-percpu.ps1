#Requires -Version 7.0
param([long]$Affinity = 0, [string]$HardwareIdPattern = '')
# irq-percpu.ps1：只读。运行 nvme-iops.ps1（16 线程），同时采样每个核的中断/秒、DPC %
# 和 CPU %；另外从注册表打印 NVMe 控制器的中断亲和策略。默认匹配全部 NVMe 控制器（PCI\CC_0108* / stornvme / rk3588nvme），
# 可经 -HardwareIdPattern 指定 InstanceId 通配符（如 'PCI\VEN_XXXX*'）。
$ErrorActionPreference = 'SilentlyContinue'
$nvmes = Get-PnpDevice -PresentOnly | Where-Object {
  if ($HardwareIdPattern) {
    $_.InstanceId -like $HardwareIdPattern
  } else {
    $_.Class -eq 'SCSIAdapter' -and $_.InstanceId -like 'PCI\*' -and (
      $_.FriendlyName -like '*NVM*' -or
      ((Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_Service -ErrorAction SilentlyContinue).Data -in 'stornvme', 'rk3588nvme') -or
      ((Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_CompatibleIds -ErrorAction SilentlyContinue).Data -like 'PCI\CC_0108*')
    )
  }
}
$nvmes | ForEach-Object {
  $k = 'HKLM:\SYSTEM\CurrentControlSet\Enum\' + $_.InstanceId + '\Device Parameters\Interrupt Management\Affinity Policy'
  $p = Get-ItemProperty -LiteralPath $k -ErrorAction SilentlyContinue
  $ov = if ($p -and $p.AssignmentSetOverride) { ($p.AssignmentSetOverride | ForEach-Object { '{0:x2}' -f $_ }) -join '' } else { '' }
  '{0} | affinity policy: DevicePolicy={1} DevicePriority={2} AssignmentSetOverride={3}' -f $_.InstanceId, $(if ($p) { $p.DevicePolicy } else { '-' }), $(if ($p) { $p.DevicePriority } else { '-' }), $ov
}
$iops = Join-Path $PSScriptRoot 'nvme-iops.ps1'
$job = Start-ThreadJob -ArgumentList $Affinity, $iops { param($a, $p) pwsh -NoProfile -File $p -Threads 16 -Seconds 20 -Affinity $a }
Start-Sleep 4
$rows = 1..12 | ForEach-Object {
  Get-CimInstance Win32_PerfFormattedData_Counters_ProcessorInformation | Where-Object Name -notmatch '_Total'
  Start-Sleep 1
}
$job | Wait-Job | Receive-Job
$rows | Group-Object Name | Sort-Object Name | ForEach-Object {
  '{0,-5} interrupts/s {1,6:N0}  DPC {2,5:N1}%  CPU {3,3:N0}%' -f $_.Name, ($_.Group | Measure-Object InterruptsPersec -Average).Average,
    ($_.Group | Measure-Object PercentDPCTime -Average).Average, ($_.Group | Measure-Object PercentProcessorTime -Average).Average
}
