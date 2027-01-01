<#
.SYNOPSIS
  为指定 PCI 设备实例开启或关闭 MSI，或恢复修改前状态（需要管理员）。

.DESCRIPTION
  写 HKLM\SYSTEM\CurrentControlSet\Enum\<实例>\Device Parameters\Interrupt Management\
  MessageSignaledInterruptProperties 下的 MSISupported（DWORD）与 MessageNumberLimit（DWORD）。
  首次修改某个实例前，将原值（或键原先不存在的标记）保存至脚本同目录的
  msi-set-backup-<实例名转义>.json，-Restore 按该文件恢复。
  修改后须重启该设备（pnputil /restart-device）或重启系统方生效；脚本仅打印命令，不自动重启设备。

.EXAMPLE
  # 查看实例 ID：pwsh -File msi-status.ps1
  pwsh -File msi-set.ps1 -InstanceId 'PCI\VEN_10EC&DEV_8125&...' -Enable -Limit 1
  pwsh -File msi-set.ps1 -InstanceId 'PCI\VEN_144D&DEV_A80A&...' -Disable
  pwsh -File msi-set.ps1 -InstanceId 'PCI\VEN_10EC&DEV_8125&...' -Restore
#>
param(
  [Parameter(Mandatory = $true)][string]$InstanceId,
  [switch]$Enable,
  [switch]$Disable,
  [int]$Limit = 0,
  [switch]$Restore
)

$ErrorActionPreference = 'Stop'
if ((@($Enable, $Disable, $Restore) | Where-Object { $_ }).Count -ne 1) { throw 'choose exactly one of -Enable, -Disable, -Restore' }
if ($Limit -lt 0) { throw '-Limit must be >= 0 (0 = leave MessageNumberLimit unchanged)' }

$base = "HKLM:\SYSTEM\CurrentControlSet\Enum\$InstanceId"
if (-not (Test-Path -LiteralPath $base)) { throw "no such device instance: $InstanceId" }
$im = "$base\Device Parameters\Interrupt Management"
$key = "$im\MessageSignaledInterruptProperties"
$backup = Join-Path $PSScriptRoot ('msi-set-backup-' + ($InstanceId -replace '[\\/:*?"<>|&]', '_') + '.json')

function Show-State([string]$label) {
  if (Test-Path -LiteralPath $key) {
    $p = Get-ItemProperty -LiteralPath $key
    Write-Output ("{0}: MSISupported={1} MessageNumberLimit={2}" -f $label, $p.MSISupported, $p.MessageNumberLimit)
  } else {
    Write-Output "${label}: (no MessageSignaledInterruptProperties key)"
  }
}

function ConvertTo-RegDword([object]$raw) {
  $u = [uint64]$raw
  if ($u -gt [uint32]::MaxValue) { throw "DWORD value out of range: $raw" }
  return [BitConverter]::ToInt32([BitConverter]::GetBytes([uint32]$u), 0)
}

Show-State 'before'

if ($Restore) {
  if (-not (Test-Path -LiteralPath $backup)) { throw "no backup file $backup" }
  $b = Get-Content -LiteralPath $backup -Raw | ConvertFrom-Json
  if (-not $b.KeyExisted) {
    if (Test-Path -LiteralPath $key) {
      # 仅移除本脚本可能写入的两个属性；键完全为空时才删除键，避免误删其他工具后续新增的属性或子键。
      foreach ($n in 'MSISupported', 'MessageNumberLimit') {
        Remove-ItemProperty -LiteralPath $key -Name $n -ErrorAction SilentlyContinue
      }
      if (-not (Get-ChildItem -LiteralPath $key) -and -not (Get-Item -LiteralPath $key).Property) {
        Remove-Item -LiteralPath $key
      }
    }
    if (-not $b.ImKeyExisted -and (Test-Path -LiteralPath $im) -and -not (Get-ChildItem -LiteralPath $im) -and -not (Get-Item -LiteralPath $im).Property) {
      Remove-Item -LiteralPath $im
    }
  } else {
    foreach ($n in 'MSISupported', 'MessageNumberLimit') {
      if ($null -eq $b.$n) { Remove-ItemProperty -LiteralPath $key -Name $n -ErrorAction SilentlyContinue }
      else { New-ItemProperty -LiteralPath $key -Name $n -PropertyType DWord -Value (ConvertTo-RegDword $b.$n) -Force | Out-Null }
    }
  }
  Remove-Item -LiteralPath $backup
} else {
  if (-not (Test-Path -LiteralPath $backup)) {
    $state = [ordered]@{ InstanceId = $InstanceId; ImKeyExisted = (Test-Path -LiteralPath $im); KeyExisted = (Test-Path -LiteralPath $key); MSISupported = $null; MessageNumberLimit = $null }
    if ($state.KeyExisted) {
      $p = Get-ItemProperty -LiteralPath $key
      $state.MSISupported = $p.MSISupported
      $state.MessageNumberLimit = $p.MessageNumberLimit
    }
    $state | ConvertTo-Json | Set-Content -LiteralPath $backup -Encoding UTF8
    Write-Output "saved original state to $backup"
  }
  if (-not (Test-Path -LiteralPath $key)) { New-Item -Path $key -Force | Out-Null }
  New-ItemProperty -LiteralPath $key -Name MSISupported -PropertyType DWord -Value ([int][bool]$Enable) -Force | Out-Null
  if ($Limit -gt 0) { New-ItemProperty -LiteralPath $key -Name MessageNumberLimit -PropertyType DWord -Value $Limit -Force | Out-Null }
}

Show-State 'after '
Write-Output "apply with: pnputil /restart-device `"$InstanceId`"   (or reboot)"
