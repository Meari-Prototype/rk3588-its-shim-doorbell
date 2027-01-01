# restore-msi-tests.ps1：将手动 MSI 测试改过的注册表项恢复为目标值并打印结果（需要管理员）。
# 单设备备份与恢复建议使用 msi-set.ps1 -Restore；本脚本用于批量复位指定的 NVMe 控制器与网卡实例。
# 删除网卡的 MessageSignaledInterruptProperties 键前，会先将原键值保存至同目录的 restore-msi-tests-backup-*.json。
# 用法：pwsh -File restore-msi-tests.ps1 [-NvmeService <name>] [-NvmeInstanceId <id>] [-NicPrefix <wildcard>] [-NicInstanceIds <id1,id2>]
param(
  [string]$NvmeService = 'rk3588nvme',
  [string]$NvmeInstanceId = '',
  [int]$DevicePolicy = 5,
  [string[]]$CoalescingTime = @('* 8'),
  [string]$NicPrefix = 'PCI\VEN_10EC&DEV_8125&*',
  [string[]]$NicInstanceIds = @()
)
$ErrorActionPreference = 'Stop'
$svc = "HKLM:\SYSTEM\CurrentControlSet\Services\$NvmeService\Parameters\Device"
if (Test-Path -LiteralPath $svc) {
  Set-ItemProperty -LiteralPath $svc -Name InterruptCoalescingTime -Value ([string[]]$CoalescingTime) -Type MultiString
  $k = Get-Item -LiteralPath $svc
  'coalescing ({0}): Entry=[{1}] Time=[{2}] ({3})' -f $NvmeService, ($k.GetValue('InterruptCoalescingEntry') -join '|'), ($k.GetValue('InterruptCoalescingTime') -join '|'), $k.GetValueKind('InterruptCoalescingTime')
} else {
  "service key not present (skipped): $svc"
}
if (-not $NvmeInstanceId) {
  $nvmeDev = Get-PnpDevice -PresentOnly -Class SCSIAdapter -ErrorAction SilentlyContinue | Where-Object {
    $_.InstanceId -like 'PCI\*' -and (
      $_.FriendlyName -like '*NVM*' -or
      ((Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_Service -ErrorAction SilentlyContinue).Data -in 'stornvme', $NvmeService) -or
      ((Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_CompatibleIds -ErrorAction SilentlyContinue).Data -like 'PCI\CC_0108*')
    )
  } | Select-Object -First 1
  if ($nvmeDev) { $NvmeInstanceId = $nvmeDev.InstanceId }
}
if ($NvmeInstanceId) {
  $im = "HKLM:\SYSTEM\CurrentControlSet\Enum\$NvmeInstanceId\Device Parameters\Interrupt Management"
  if (Test-Path -LiteralPath "$im\Affinity Policy") {
    Set-ItemProperty -LiteralPath "$im\Affinity Policy" -Name DevicePolicy -Value $DevicePolicy -Type DWord
    if ((Get-Item -LiteralPath "$im\Affinity Policy").GetValueNames() -contains 'AssignmentSetOverride') {
      Remove-ItemProperty -LiteralPath "$im\Affinity Policy" -Name AssignmentSetOverride
    }
    if (Test-Path -LiteralPath "$im\MessageSignaledInterruptProperties") {
      Set-ItemProperty -LiteralPath "$im\MessageSignaledInterruptProperties" -Name MSISupported -Value 1 -Type DWord
    }
    $ap = Get-Item -LiteralPath "$im\Affinity Policy"
    $ms = Get-ItemProperty -LiteralPath "$im\MessageSignaledInterruptProperties" -ErrorAction SilentlyContinue
    'NVMe {0}: DevicePolicy={1} DevicePriority={2} override present={3} MSISupported={4}' -f $NvmeInstanceId, $ap.GetValue('DevicePolicy'), $ap.GetValue('DevicePriority'),
      ($ap.GetValueNames() -contains 'AssignmentSetOverride'), $(if ($ms) { $ms.MSISupported } else { '-' })
  } else {
    "NVMe Affinity Policy key not present (skipped): $im\Affinity Policy"
  }
} else {
  'NVMe controller not found (skipped)'
}
$NicInstanceIds = @($NicInstanceIds | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
if (-not $NicInstanceIds) {
  $NicInstanceIds = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like $NicPrefix } | ForEach-Object { $_.InstanceId })
}
foreach ($id in $NicInstanceIds) {
  $m = "HKLM:\SYSTEM\CurrentControlSet\Enum\$id\Device Parameters\Interrupt Management\MessageSignaledInterruptProperties"
  if (Test-Path -LiteralPath $m) {
    $safe = $id -replace '[\\/:*?"<>|&]', '_'
    $bak = Join-Path $PSScriptRoot ("restore-msi-tests-backup-$safe.json")
    $props = [ordered]@{}
    $item = Get-Item -LiteralPath $m
    foreach ($vn in $item.GetValueNames()) { $props[$vn] = $item.GetValue($vn) }
    [ordered]@{ InstanceId = $id; Key = $m; Properties = $props } | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $bak -Encoding UTF8
    "NIC $id backed up to $bak"
    Remove-Item -LiteralPath $m -Force
  }
  'NIC {0}: MSI key present={1}' -f $id, (Test-Path -LiteralPath $m)
}
