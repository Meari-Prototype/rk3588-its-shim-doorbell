# s4-probe.ps1：休眠恢复测试的取证工具，需要管理员权限。
#   before：启动标记进程（计划任务，以 SYSTEM 运行，不随 ssh 会话结束），记录开机时间、标记进程号与创建时间、
#           转储文件、WHEA 事件数、所有匹配 -PhantomIdPattern（默认 PCI\VEN_4800*）的设备节点，存到同目录的 s4-probe-state.json。
#   after ：与 before 对比。当开机时间不变且标记进程（同一进程号、同一创建时间）仍在时，说明系统从休眠恢复，
#           不是冷启动。再列出 before 之后的电源与启动事件、新转储、新设备节点，以及 SD 卡槽控制器、
#           NVMe 与垫片的状态。加 -Cleanup 时最后删除标记任务、进程与状态文件。
# 默认 PCI\VEN_4800* 为部分 RTL8125 MAC 字节导致的虚假设备节点 ID，可按目标板经 -PhantomIdPattern 覆盖。
# SD 卡槽控制器默认 ACPI\RKCPFE2C\0，可经 -SdId 覆盖。
# 程序输出使用英文（避免 SSH 回传中文乱码）；事件仅输出编号与来源，不输出本地化消息正文。
param(
  [Parameter(Mandatory)][ValidateSet('before', 'after')][string]$Step,
  [string]$PhantomIdPattern = 'PCI\VEN_4800*',
  [string]$SdId = 'ACPI\RKCPFE2C\0',
  [string]$HardwareIdPattern = '',
  [switch]$Cleanup
)
$ErrorActionPreference = 'Stop'
$stateFile = Join-Path $PSScriptRoot 's4-probe-state.json'
$taskName = 'rock5t-s4-marker'
$tag = 'rock5t-s4-marker'

function Get-Marker {
  Get-CimInstance Win32_Process -Filter "Name = 'powershell.exe'" | Where-Object { $_.CommandLine -like "*$tag*" } | Select-Object -First 1
}
function Get-Dumps {
  @(Get-ChildItem C:\Windows\Minidump -File -ErrorAction SilentlyContinue) + @(Get-Item C:\Windows\MEMORY.DMP -ErrorAction SilentlyContinue) |
    ForEach-Object { '{0} {1:s}' -f $_.FullName, $_.LastWriteTime }
}
function Get-Nodes {
  @(Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like $PhantomIdPattern } | ForEach-Object { $_.InstanceId })
}
function Get-WheaCount {
  @(Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Microsoft-Windows-WHEA-Logger' } -ErrorAction SilentlyContinue).Count
}
function Get-ShimCode {
  $out = "$(& (Join-Path $PSScriptRoot 'uefivar.ps1') -Name ItsShimStatus -Guid 10f41c33-a468-42cd-85ee-7043213f73a3 2>&1 | Select-Object -Last 1)"
  if ($out -match 'data=([0-9A-Fa-f ]+)$') {
    $bytes = [byte[]]($Matches[1].Trim() -split '\s+' | ForEach-Object { [Convert]::ToByte($_, 16) })
    if ($bytes.Length -ge 8) { return [BitConverter]::ToInt32($bytes, 4) }
  }
  return -1
}
function Get-NvmeMsi {
  $irqs = Get-CimInstance Win32_PnPAllocatedResource | Where-Object { $_.Antecedent.CimClass.CimClassName -eq 'Win32_IRQResource' }
  $nvme = Get-PnpDevice -PresentOnly -Class SCSIAdapter -ErrorAction SilentlyContinue | Where-Object {
    if ($HardwareIdPattern) {
      $_.InstanceId -like $HardwareIdPattern
    } else {
      $_.InstanceId -like 'PCI\*' -and (
        $_.FriendlyName -like '*NVM*' -or
        ((Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_Service -ErrorAction SilentlyContinue).Data -in 'stornvme', 'rk3588nvme') -or
        ((Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_CompatibleIds -ErrorAction SilentlyContinue).Data -like 'PCI\CC_0108*')
      )
    }
  } | Select-Object -First 1
  if (-not $nvme) { return 'NVMe controller not found' }
  $mine = @($irqs | Where-Object { $_.Dependent.DeviceID -eq $nvme.InstanceId } | ForEach-Object { [uint32]$_.Antecedent.IRQNumber })
  'NVMe irqs={0} msi={1}' -f $mine.Count, @($mine | Where-Object { $_ -ge [uint32]2147483648 }).Count
}
function Get-SdSummary {
  $sd = Get-PnpDevice -InstanceId $SdId -ErrorAction SilentlyContinue
  if (-not $sd) { return "(absent: $SdId)" }
  $prob = (Get-PnpDeviceProperty -InstanceId $SdId -KeyName DEVPKEY_Device_ProblemCode -ErrorAction SilentlyContinue).Data
  return '{0}, problem {1}' -f $sd.Status, $prob
}

$now = Get-Date
$boot = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime
if ($Step -eq 'before') {
  $ps = "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe"
  $action = New-ScheduledTaskAction -Execute $ps -Argument "-NoProfile -WindowStyle Hidden -Command `"Start-Sleep -Seconds 86400 # $tag`""
  $principal = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
  $settings = New-ScheduledTaskSettingsSet -ExecutionTimeLimit (New-TimeSpan -Days 2) -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries
  Register-ScheduledTask -TaskName $taskName -Action $action -Principal $principal -Settings $settings -Force | Out-Null
  Start-ScheduledTask -TaskName $taskName
  Start-Sleep -Seconds 3
  $m = Get-Marker
  if (-not $m) { throw 'marker process did not start' }
  $state = [ordered]@{
    Time = $now.ToString('o'); Boot = $boot.ToString('s'); MarkerPid = $m.ProcessId; MarkerCreated = $m.CreationDate.ToString('o')
    Dumps = @(Get-Dumps); Nodes = @(Get-Nodes); Whea = Get-WheaCount
  }
  $state | ConvertTo-Json | Set-Content -Path $stateFile -Encoding utf8
  'before: now {0:s}, boot {1}, marker pid {2} created {3:s}, WHEA {4}, dumps {5}, {7} nodes {6}' -f $now, $state.Boot, $m.ProcessId, $m.CreationDate, $state.Whea, $state.Dumps.Count, $state.Nodes.Count, $PhantomIdPattern
  $state.Nodes | ForEach-Object { "  node $_" }
  'SD controller: ' + (Get-SdSummary) + '; ' + (Get-NvmeMsi) + '; shim status ' + (Get-ShimCode)
  return
}

if (-not (Test-Path -LiteralPath $stateFile -PathType Leaf)) {
  throw "state file not found: $stateFile (run -Step before first)"
}
$b = Get-Content -LiteralPath $stateFile -Raw | ConvertFrom-Json
$since = [datetime]$b.Time
$m = Get-Marker
# PowerShell 7 的 ConvertFrom-Json 会把 ISO 8601 字符串转成 DateTime，5.1 不会；统一转成 DateTime 后按秒比较。
$bBoot = ([datetime]$b.Boot).ToString('s')
$bMarker = ([datetime]$b.MarkerCreated).ToString('s')
$resumed = ($boot.ToString('s') -eq $bBoot) -and $m -and ($m.ProcessId -eq $b.MarkerPid) -and ($m.CreationDate.ToString('s') -eq $bMarker)
'after: now {0:s}; boot {1} (before {2}); marker {3} (before pid {4} created {5})' -f $now, $boot.ToString('s'), $bBoot, $(if ($m) { "pid $($m.ProcessId) created $($m.CreationDate.ToString('s'))" } else { 'gone' }), $b.MarkerPid, $bMarker
'result: ' + $(if ($resumed) { 'RESUMED from hibernation (same boot, same marker process)' } else { 'NOT a resume (new boot or marker gone)' })
'events since before (System log):'
$ids = @{ 'Microsoft-Windows-Kernel-Power' = @(41, 42, 107, 187); 'Microsoft-Windows-Kernel-Boot' = @(16, 18, 25, 27, 32, 158); 'Microsoft-Windows-Power-Troubleshooter' = @(1);
  'Microsoft-Windows-Kernel-General' = @(1, 12); 'Microsoft-Windows-WER-SystemErrorReporting' = @(1001); 'Microsoft-Windows-WHEA-Logger' = $null; 'EventLog' = @(6008) }
Get-WinEvent -FilterHashtable @{ LogName = 'System'; StartTime = $since } -ErrorAction SilentlyContinue |
  Where-Object { $ids.ContainsKey($_.ProviderName) -and ($null -eq $ids[$_.ProviderName] -or $ids[$_.ProviderName] -contains $_.Id) } |
  Sort-Object TimeCreated | ForEach-Object {
    $extra = ''
    if ($_.ProviderName -eq 'Microsoft-Windows-Kernel-Power' -and $_.Id -eq 41) {
      $x = [xml]$_.ToXml(); $d = @{}
      foreach ($item in @($x.Event.EventData.Data)) {
        if ($null -ne $item -and $item.Name) { $d[$item.Name] = $item.'#text' }
      }
      $extra = ' BugcheckCode={0} P1={1} SleepInProgress={2} Checkpoint={3}' -f $d.BugcheckCode, $d.BugcheckParameter1, $d.SleepInProgress, $d.Checkpoint
    }
    if ($_.ProviderName -eq 'Microsoft-Windows-Kernel-Boot' -and $_.Id -eq 16) { $extra = ' ' + (($_.Properties | ForEach-Object { '0x{0:X}' -f $_.Value }) -join ',') }
    '  {0:HH:mm:ss} {1} {2}{3}' -f $_.TimeCreated, ($_.ProviderName -replace '^Microsoft-Windows-', ''), $_.Id, $extra
  }
$dumps = @(Get-Dumps | Where-Object { $b.Dumps -notcontains $_ })
'new dumps: ' + $(if ($dumps) { $dumps -join '; ' } else { 'none' })
$nodes = @(Get-Nodes | Where-Object { $b.Nodes -notcontains $_ })
'new {0} nodes: {1}' -f $PhantomIdPattern, $(if ($nodes) { $nodes -join '; ' } else { 'none' })
'WHEA events: {0} (before {1})' -f (Get-WheaCount), $b.Whea
'SD controller: ' + (Get-SdSummary)
(Get-NvmeMsi) + '; shim status ' + (Get-ShimCode)
'problem devices: ' + @(Get-PnpDevice -PresentOnly | Where-Object { $_.Status -ne 'OK' }).Count
if ($Cleanup) {
  if ($m) { Stop-Process -Id $m.ProcessId -Force -ErrorAction SilentlyContinue }
  Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue
  Remove-Item -LiteralPath $stateFile -Force -ErrorAction SilentlyContinue
  'marker task, process, and state file removed'
}
