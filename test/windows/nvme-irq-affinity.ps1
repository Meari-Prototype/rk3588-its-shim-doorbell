# nvme-irq-affinity.ps1 [-Revert]：把 NVMe 控制器的中断固定到 Cortex-A76 核（默认 CPU4..7，0xF0）。
# 设置 "Affinity Policy" DevicePolicy=4（IrqPolicySpecifiedProcessors），AssignmentSetOverride=0xF0。
# 原值仅保存一次至脚本同目录的 nvme-irq-affinity.orig.json；-Revert 校验键一致后恢复并清理备份。修改后须重启生效。
param([switch]$Revert, [string]$HardwareIdPattern = '')
$ErrorActionPreference = 'Stop'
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
if (-not $d) { throw 'NVMe controller not found' }
$key = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($d.InstanceId)\Device Parameters\Interrupt Management\Affinity Policy"
if (-not (Test-Path -LiteralPath $key)) {
  if ($Revert) { throw "registry key does not exist: $key" }
  New-Item -Path $key -Force | Out-Null
}
$orig = Join-Path $PSScriptRoot 'nvme-irq-affinity.orig.json'
$cur = Get-ItemProperty -LiteralPath $key
if ($Revert) {
  if (-not (Test-Path -LiteralPath $orig)) { throw "backup file not found: $orig" }
  $o = Get-Content -LiteralPath $orig -Raw | ConvertFrom-Json
  if ($o.Key -ne $key) { throw "backup key mismatch: backup has '$($o.Key)', current device key is '$key'" }
  if ($null -eq $o.DevicePolicy) {
    Remove-ItemProperty -LiteralPath $key -Name DevicePolicy -ErrorAction SilentlyContinue
  } else {
    Set-ItemProperty -LiteralPath $key -Name DevicePolicy -Value ([int]$o.DevicePolicy) -Type DWord
  }
  if ($o.AssignmentSetOverride) {
    Set-ItemProperty -LiteralPath $key -Name AssignmentSetOverride -Value ([Convert]::FromBase64String($o.AssignmentSetOverride)) -Type Binary
  } else {
    Remove-ItemProperty -LiteralPath $key -Name AssignmentSetOverride -ErrorAction SilentlyContinue
  }
  Remove-Item -LiteralPath $orig
  "restored and removed backup: $orig"
} else {
  if (-not (Test-Path -LiteralPath $orig)) {
    [pscustomobject]@{
      Key = $key
      DevicePolicy = $cur.DevicePolicy
      AssignmentSetOverride = if ($null -ne $cur.AssignmentSetOverride) { [Convert]::ToBase64String($cur.AssignmentSetOverride) } else { $null }
    } | ConvertTo-Json | Set-Content -LiteralPath $orig -Encoding UTF8
    "orig saved: $orig"
  }
  Set-ItemProperty -LiteralPath $key -Name DevicePolicy -Value 4 -Type DWord
  Set-ItemProperty -LiteralPath $key -Name AssignmentSetOverride -Value ([byte[]](0xF0, 0, 0, 0, 0, 0, 0, 0)) -Type Binary
}
$n = Get-ItemProperty -LiteralPath $key
"key=$key"
"DevicePolicy=$($n.DevicePolicy) AssignmentSetOverride=$(if ($n.AssignmentSetOverride) { ($n.AssignmentSetOverride | ForEach-Object { '{0:X2}' -f $_ }) -join ' ' } else { '(none)' })"
