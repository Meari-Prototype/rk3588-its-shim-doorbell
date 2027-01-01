# vbs-test.ps1：用于"垫片 + VBS 强制模式"测试。只改注册表，从不用 UEFI 锁
# （Locked 写为 0）。各值在 HKLM\SYSTEM\CurrentControlSet\Control\DeviceGuard 下，依据
# https://learn.microsoft.com/windows/security/hardware-security/enable-virtualization-based-protection-of-code-integrity
#   -Show       Secure Boot、BitLocker、hypervisorlaunchtype、DeviceGuard 各值、Win32_DeviceGuard 状态（只读）
#   -Backup     把 DeviceGuard 各值和 hypervisorlaunchtype 存到 vbs-test-backup.json（不覆盖已有文件）
#   -EnableVbs  EnableVirtualizationBasedSecurity=1，RequirePlatformSecurityFeatures=-Require，Locked=0，
#               hypervisorlaunchtype auto
#   -Mandatory  Mandatory=1（hypervisor 或 Secure Kernel 加载失败时 OS 加载器拒绝启动）
#   -Restore    原样恢复 -Backup 保存的值（原先不存在的值会被删除；不能与 -Backup/-EnableVbs/-Mandatory 同用）
[CmdletBinding(DefaultParameterSetName = 'show')]
param(
  [Parameter(ParameterSetName = 'show')][switch]$Show,
  [Parameter(ParameterSetName = 'apply')][switch]$Backup,
  [Parameter(ParameterSetName = 'apply')][switch]$EnableVbs,
  [Parameter(ParameterSetName = 'apply')][switch]$Mandatory,
  [Parameter(ParameterSetName = 'apply')][int]$Require = 1,
  [Parameter(ParameterSetName = 'restore', Mandatory = $true)][switch]$Restore
)
$ErrorActionPreference = 'Stop'
$key = 'HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard'
$names = 'EnableVirtualizationBasedSecurity', 'RequirePlatformSecurityFeatures', 'Locked', 'Mandatory'
$bak = Join-Path $PSScriptRoot 'vbs-test-backup.json'
function Invoke-BcdEdit([string[]]$BcdArgs) {
  $out = & bcdedit @BcdArgs 2>&1
  if ($LASTEXITCODE -ne 0) { throw "bcdedit $($BcdArgs -join ' ') failed ($LASTEXITCODE): $out" }
  return $out
}
function Get-Hvlt {
  $l = Invoke-BcdEdit @('/enum', '{current}') | Select-String -Pattern 'hypervisorlaunchtype'
  if ($l) { ($l.Line -split '\s+')[-1] } else { '(not set)' }
}
function Get-Vals {
  $o = [ordered]@{}; $k = Get-Item -LiteralPath $key -ErrorAction SilentlyContinue
  foreach ($n in $names) { $o[$n] = if ($k -and ($k.GetValueNames() -contains $n)) { $k.GetValue($n) } else { $null } }
  $o
}

if ($Backup) {
  if (Test-Path -LiteralPath $bak) { throw "backup exists: $bak" }
  $o = Get-Vals; $o['hypervisorlaunchtype'] = Get-Hvlt
  $o | ConvertTo-Json | Set-Content -LiteralPath $bak -Encoding utf8
  "backup written: $bak"
}
if ($EnableVbs) {
  if (-not (Test-Path -LiteralPath $bak)) { throw 'run -Backup first' }
  if (-not (Test-Path -LiteralPath $key)) { New-Item -Path $key -Force | Out-Null }
  New-ItemProperty -LiteralPath $key -Name EnableVirtualizationBasedSecurity -PropertyType DWord -Value 1 -Force | Out-Null
  New-ItemProperty -LiteralPath $key -Name RequirePlatformSecurityFeatures -PropertyType DWord -Value $Require -Force | Out-Null
  New-ItemProperty -LiteralPath $key -Name Locked -PropertyType DWord -Value 0 -Force | Out-Null
  Invoke-BcdEdit @('/set', '{current}', 'hypervisorlaunchtype', 'auto') | Out-Null
}
if ($Mandatory) {
  if (-not (Test-Path -LiteralPath $bak)) { throw 'run -Backup first' }
  New-ItemProperty -LiteralPath $key -Name Mandatory -PropertyType DWord -Value 1 -Force | Out-Null
}
if ($Restore) {
  if (-not (Test-Path -LiteralPath $bak -PathType Leaf)) { throw "backup file not found: $bak" }
  $b = Get-Content -LiteralPath $bak -Raw | ConvertFrom-Json
  foreach ($n in $names) {
    if ($null -eq $b.$n) { Remove-ItemProperty -LiteralPath $key -Name $n -ErrorAction SilentlyContinue }
    else { New-ItemProperty -LiteralPath $key -Name $n -PropertyType DWord -Value ([int]$b.$n) -Force | Out-Null }
  }
  if ($b.hypervisorlaunchtype -eq '(not set)') { Invoke-BcdEdit @('/deletevalue', '{current}', 'hypervisorlaunchtype') | Out-Null }
  else { Invoke-BcdEdit @('/set', '{current}', 'hypervisorlaunchtype', $b.hypervisorlaunchtype) | Out-Null }
  Remove-Item -LiteralPath $bak
  'restored from backup (backup file removed)'
}
# 总是显示状态。
$sb = try { [string](Confirm-SecureBootUEFI) } catch { 'unsupported: ' + $_.Exception.Message }
'Secure Boot: ' + $sb
$bl = try { (Get-BitLockerVolume -MountPoint $env:SystemDrive).ProtectionStatus } catch { 'n/a' }
'BitLocker on {0}: {1}' -f $env:SystemDrive, $bl
'hypervisorlaunchtype: ' + (Get-Hvlt)
'DeviceGuard: ' + (((Get-Vals).GetEnumerator() | ForEach-Object { '{0}={1}' -f $_.Key, $(if ($null -eq $_.Value) { '-' } else { $_.Value }) }) -join ' ')
$dg = Get-CimInstance -Namespace root\Microsoft\Windows\DeviceGuard -ClassName Win32_DeviceGuard -ErrorAction SilentlyContinue
if ($dg) {
  'Win32_DeviceGuard: VBS status {0} (0 off, 1 enabled not running, 2 running) | available {1} | required {2} | services running {3}' -f `
    $dg.VirtualizationBasedSecurityStatus, ($dg.AvailableSecurityProperties -join ','), ($dg.RequiredSecurityProperties -join ','), ($dg.SecurityServicesRunning -join ',')
}
'HypervisorPresent: ' + (Get-CimInstance Win32_ComputerSystem).HypervisorPresent
