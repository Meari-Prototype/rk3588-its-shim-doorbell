# msi-brief.ps1：rk3588-its-shim-doorbell。只读，每个 PCI 设备一行：名字、中断能力、注册表里的 MSISupported /
# MessageNumberLimit，以及 Windows 分配的中断（Win32_PnPAllocatedResource）：线中断显示为 GSIV，消息信号中断
# 显示为 >= 0x80000000 的 IRQ 号（计为 msi）。
$ErrorActionPreference = 'Stop'
$alloc = @(Get-CimInstance Win32_PnPAllocatedResource)
$irqs = @{}
foreach ($a in $alloc) {
  if ($a.Antecedent.CimClass.CimClassName -ne 'Win32_IRQResource') { continue }
  $id = $a.Dependent.DeviceID
  $n = [uint32]$a.Antecedent.IRQNumber
  if (-not $irqs.ContainsKey($id)) { $irqs[$id] = @() }
  $irqs[$id] += $n
}
foreach ($d in Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\*') {
  $caps = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_PciDevice_InterruptSupport -ErrorAction SilentlyContinue).Data
  $max = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_PciDevice_InterruptMessageMaximum -ErrorAction SilentlyContinue).Data
  $k = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($d.InstanceId)\Device Parameters\Interrupt Management\MessageSignaledInterruptProperties"
  $p = Get-ItemProperty -LiteralPath $k -ErrorAction SilentlyContinue
  $list = @($irqs[$d.InstanceId] | Where-Object { $null -ne $_ })
  $msi = @($list | Where-Object { $_ -ge 2147483648 }).Count
  $line = @($list | Where-Object { $_ -lt 2147483648 })
  '{0} | {1} | support={2} maxmsg={3} | MSISupported={4} limit={5} | irqs={6} msi={7}{8} | {9}' -f $d.FriendlyName, $d.Status, $caps, $max,
    $(if ($p -and $null -ne $p.MSISupported) { $p.MSISupported } else { '-' }), $(if ($p -and $null -ne $p.MessageNumberLimit) { $p.MessageNumberLimit } else { '-' }),
    $list.Count, $msi, $(if ($line) { ' gsiv=' + ($line -join ',') } else { '' }), $d.InstanceId
}
