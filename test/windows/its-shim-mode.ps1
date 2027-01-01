# its-shim-mode.ps1：在 Windows 里查看或设置 GIC ITS 垫片模式（UEFI 变量 ItsShimMode）。
# 需要提升权限的 shell。下一次完整重启时生效（休眠恢复不算）。
#   its-shim-mode.ps1                 显示变量、hypervisor 启动类型以及是否在用 MSI
#   its-shim-mode.ps1 -Mode once      仅下一次启动开启（写 2；固件在那次启动的早期改回 0）
#   its-shim-mode.ps1 -Mode on        开启（写 1；经 ITS 使用 MSI，无法运行 Hyper-V）
#   its-shim-mode.ps1 -Mode off       关闭（写 0；使用 INTx，可运行 Hyper-V）
#   its-shim-mode.ps1 -Value 9        原始值（0..255）：位 1:0 为 0 关闭、1 开启、2 仅下次启动，位 3 诊断；如 9 = 开启 + 诊断
#   on/once/-Value 会把 hypervisorlaunchtype 设为 off（EL2 归垫片）；off 不动它，除非给了 -HypervisorAuto
[CmdletBinding(DefaultParameterSetName = 'mode')]
param(
  [Parameter(ParameterSetName = 'mode')][ValidateSet('show', 'off', 'on', 'once')][string]$Mode = 'show',
  [Parameter(ParameterSetName = 'raw', Mandatory = $true)][ValidateRange(0, 255)][int]$Value,
  [Parameter(ParameterSetName = 'mode')][switch]$HypervisorAuto
)
$ErrorActionPreference = 'Stop'
$guid = '10f41c33-a468-42cd-85ee-7043213f73a3'
$uefivar = Join-Path $PSScriptRoot 'uefivar.ps1'
$map = @{ off = 0; on = 1; once = 2 }
if ($PSCmdlet.ParameterSetName -eq 'raw') {
  $Mode = 'raw'
  $target = $Value
} elseif ($Mode -ne 'show') {
  $target = $map[$Mode]
}

if ($Mode -ne 'show') {
  & $uefivar -Name ItsShimMode -Guid $guid -SetHex ('{0:X2}' -f $target) -Attributes 7 | Select-Object -Last 1
  $hv = if ($target -ne 0) { 'off' } elseif ($HypervisorAuto) { 'auto' } else { $null }
  if ($hv) {
    $out = bcdedit /set '{current}' hypervisorlaunchtype $hv 2>&1
    if ($LASTEXITCODE -ne 0) { throw "bcdedit /set hypervisorlaunchtype $hv failed ($LASTEXITCODE): $out" }
    "hypervisorlaunchtype -> $hv"
  }
  'restart (not shutdown + power on with Fast Startup) for it to take effect'
  return
}

& $uefivar -Name ItsShimMode -Guid $guid
(bcdedit /enum '{current}' | Select-String hypervisorlaunchtype) -replace '\s+', ' '
# PCI 设备：已分配的中断。消息信号中断显示为大于 0x80000000 的 IRQ 号
# （在设备管理器里是负数）。InterruptSupport 表示设备能做什么：1 线中断，2 MSI，4 MSI-X。
$irqs = Get-CimInstance Win32_PnPAllocatedResource | Where-Object { $_.Antecedent.CimClass.CimClassName -eq 'Win32_IRQResource' }
Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'PCI\VEN_*' -and $_.Class -ne 'System' } | ForEach-Object {
  $id = $_.InstanceId
  $p = Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_PciDevice_InterruptSupport, DEVPKEY_PciDevice_InterruptMessageMaximum -ErrorAction SilentlyContinue
  $mine = @($irqs | Where-Object { $_.Dependent.DeviceID -eq $id } | ForEach-Object { [uint32]$_.Antecedent.IRQNumber })
  $msi = @($mine | Where-Object { $_ -ge [uint32]2147483648 }).Count
  '{0} | support={1} maxmsg={2} | irqs={3} msi={4} | {5}' -f $_.FriendlyName, ($p | Where-Object KeyName -like '*Support').Data,
    ($p | Where-Object KeyName -like '*Maximum').Data, $mine.Count, $msi, $id
}
