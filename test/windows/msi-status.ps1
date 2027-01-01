<#
.SYNOPSIS
  rk3588-its-shim-doorbell：列出所有 PCI 设备的 MSI 注册表设置与当前分到的中断（只读）。

.DESCRIPTION
  对每个 PCI 设备打印：名称、实例 ID、状态与问题码、
  Device Parameters\Interrupt Management\MessageSignaledInterruptProperties 下的
  MSISupported / MessageNumberLimit，以及 Win32_PnPAllocatedResource 里分到的 IRQ。
  线中断在 RK3588 上显示为 GSIV（如 PCIe INTx 272/277/282/287/292）；使用 MSI 时会显示 GSIV 456-511 或
  Windows 分配的消息中断编号（负值 / >= 0x80000000）。
  不写任何东西，可在任何 Windows 上运行。

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File msi-status.ps1
  powershell -ExecutionPolicy Bypass -File msi-status.ps1 -Csv msi-status.csv
#>
param(
  [string]$Csv
)

$ErrorActionPreference = 'Stop'

# 设备 -> IRQ 列表（Win32_PnPAllocatedResource 的 Antecedent 是资源，Dependent 是设备）
$irqByDevice = @{}
foreach ($a in Get-CimInstance -ClassName Win32_PnPAllocatedResource) {
  if ($a.Antecedent.CimClass.CimClassName -ne 'Win32_IRQResource') { continue }
  $irq = (Get-CimInstance -InputObject $a.Antecedent).IRQNumber
  $dev = $a.Dependent.DeviceID
  if (-not $irqByDevice.ContainsKey($dev)) { $irqByDevice[$dev] = New-Object System.Collections.Generic.List[int] }
  # 消息中断在 WMI 里是负数（设备管理器显示成 0xFFFFFFxx (-nn)），被当成 UInt32 读出，这里转回有符号
  $irqByDevice[$dev].Add([BitConverter]::ToInt32([BitConverter]::GetBytes([uint32]$irq), 0))
}

$rows = foreach ($d in Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'PCI\*' } | Sort-Object InstanceId) {
  $key = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($d.InstanceId)\Device Parameters\Interrupt Management\MessageSignaledInterruptProperties"
  $msi = $null; $limit = $null
  if (Test-Path -LiteralPath $key) {
    $p = Get-ItemProperty -LiteralPath $key
    $msi = $p.MSISupported
    $limit = $p.MessageNumberLimit
  }
  $loc = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEVPKEY_Device_LocationInfo' -ErrorAction SilentlyContinue).Data
  $problem = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEVPKEY_Device_ProblemCode' -ErrorAction SilentlyContinue).Data
  # 设备能力（与平台无关）：bit0 INTx，bit1 MSI，bit2 MSI-X；MessageMaximum 是设备最多能要的消息数
  $isup = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEVPKEY_PciDevice_InterruptSupport' -ErrorAction SilentlyContinue).Data
  $imax = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName 'DEVPKEY_PciDevice_InterruptMessageMaximum' -ErrorAction SilentlyContinue).Data
  $caps = if ($null -ne $isup) { (@(@{1 = 'INTx'; 2 = 'MSI'; 4 = 'MSI-X' }.GetEnumerator() | Sort-Object Name | Where-Object { $isup -band $_.Name } | ForEach-Object Value) -join '+') } else { '' }
  $all = if ($irqByDevice.ContainsKey($d.InstanceId)) { @($irqByDevice[$d.InstanceId] | Sort-Object) } else { @() }
  $lines = @($all | Where-Object { $_ -ge 0 })
  $msgs = @($all | Where-Object { $_ -lt 0 })
  # 表格里线中断照列编号（本板 PCIe INTx 是 272/277/282/287/292），消息中断只给条数；完整列表在 IrqRaw
  $irqs = @($lines | ForEach-Object { "$_" })
  if ($msgs.Count) { $irqs += "msg x$($msgs.Count)" }
  [pscustomobject]@{
    Name               = $d.FriendlyName
    Status             = $d.Status
    Problem            = $problem
    Caps               = $caps
    MsgMax             = $imax
    MSISupported       = $msi
    MessageNumberLimit = $limit
    IRQ                = ($irqs -join ' ')
    IrqRaw             = ($all -join ' ')
    Location           = $loc
    InstanceId         = $d.InstanceId
  }
}

$rows | Format-Table -AutoSize -Wrap Name, Status, Problem, Caps, MsgMax, MSISupported, MessageNumberLimit, IRQ, Location
$rows | Format-List Name, InstanceId, IrqRaw | Out-String -Width 4096 | Write-Output
if ($Csv) {
  $rows | Export-Csv -NoTypeInformation -Encoding UTF8 -Path $Csv
  Write-Output "saved $Csv"
}
