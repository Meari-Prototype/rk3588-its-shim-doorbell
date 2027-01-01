# nvme-irq-state.ps1：只读。列出 PCI 存储控制器的驱动版本、中断资源、中断合并和亲和策略，
# 并以与显示语言无关的 WMI 计数器（Win32_PerfFormattedData_Counters_ProcessorInformation）采样每个逻辑核的中断/秒。
$ErrorActionPreference = 'SilentlyContinue'
$dev = Get-PnpDevice -PresentOnly | Where-Object { $_.Class -eq 'SCSIAdapter' -and $_.InstanceId -like 'PCI\*' }
foreach ($d in $dev) {
  "== $($d.FriendlyName) | $($d.InstanceId) | $($d.Status)"
  $svc = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_Service).Data
  $drvver = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_DriverVersion).Data
  $inf = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_DriverInfPath).Data
  $prov = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_DriverProvider).Data
  "service=$svc driverver=$drvver inf=$inf provider=$prov"
  $img = (Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Services\$svc").ImagePath
  $p = $img -replace '^\\SystemRoot', $env:SystemRoot -replace '^System32', "$env:SystemRoot\System32"
  if (Test-Path -LiteralPath $p) { $f = Get-Item -LiteralPath $p; "image=$p size=$($f.Length) ver=$($f.VersionInfo.FileVersion) sha256=$((Get-FileHash -LiteralPath $p).Hash.Substring(0,16))" }
  "-- $svc\Parameters\Device:"
  (Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Services\$svc\Parameters\Device" | Select-Object * -ExcludeProperty PS* | Format-List | Out-String -Width 200).Trim()
  $im = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($d.InstanceId)\Device Parameters\Interrupt Management"
  "-- Interrupt Management:"
  Get-ChildItem -LiteralPath $im -Recurse | ForEach-Object { $_.Name -replace '^.*Interrupt Management', '  IM'; (Get-ItemProperty -LiteralPath $_.PSPath | Select-Object * -ExcludeProperty PS* | Format-List | Out-String).Trim() }
  "-- IRQ resources:"
  $id = $d.InstanceId.Replace('\', '\\')
  Get-CimInstance Win32_PnPAllocatedResource | Where-Object { $_.Dependent -like "*$id*" } | ForEach-Object { $_.Antecedent.ToString() }
}
"== processors: $((Get-CimInstance Win32_Processor | Measure-Object -Property NumberOfLogicalProcessors -Sum).Sum)"
"== interrupts/s per CPU (3 s sample):"
$null = Get-CimInstance Win32_PerfFormattedData_Counters_ProcessorInformation | Where-Object Name -notmatch '_Total'
$samples = 1..3 | ForEach-Object {
  Start-Sleep 1
  Get-CimInstance Win32_PerfFormattedData_Counters_ProcessorInformation | Where-Object Name -notmatch '_Total'
}
$samples | Group-Object Name | Sort-Object Name | ForEach-Object {
  '{0} {1:N0}' -f $_.Name, ($_.Group | Measure-Object InterruptsPersec -Average).Average
}
