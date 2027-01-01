#Requires -Version 7.0
# rock5t-mode.ps1：在 Radxa ROCK 5T（或通过 -SdId/-NicPrefix 适配的其他 RK3588 开发板）的 Windows 上切换虚拟化模式与 MSI 模式。需要管理员。
#
# 两种模式：
#   virt：垫片关闭（ItsShimMode=0），hypervisorlaunchtype auto。可运行 Hyper-V、VBS、WSL2。PCIe 设备使用 INTx。
#         休眠关闭：NVMe 在 INTx 下休眠恢复会因中断风暴蓝屏 0x133。
#   msi ：垫片开启（ItsShimMode=1），hypervisorlaunchtype off（EL2 由垫片占用）。PCIe 设备使用 MSI/MSI-X。
#         休眠开启，并写 Control\Power\PoFxSystemIrpWaitForReportDevicePowered=0。
#         原因：该值缺省为 1，内核在休眠恢复时让每个 PoFx 设备的 S0 请求等待驱动调用 PoFxReportDevicePoweredOn。
#         微软 sdport.sys 在恢复路径上不调用该接口，SD 卡槽控制器（默认 ACPI\RKCPFE2C\0）的 S0 请求无法完成，
#         约 2 分钟后蓝屏 0x9F（参数 1 为 3）。设为 0 后内核不再等待。
#         加 -DisableSdController 时改为禁用 SD 卡槽控制器，不写该值。
#         加 -NoHibernate 时不开休眠，以上两项均不修改。
#         另外，收尾任务为匹配 -NicPrefix（默认 RTL8125：PCI\VEN_10EC&DEV_8125&）的网卡写 MSISupported=1 并重启该设备。
#         原因：该网卡驱动未声明 MSISupported，默认使用线中断；该值按设备实例保存，
#         而两种模式下同一块网卡的设备实例可能不同，因此在 msi 模式下确认垫片运行后再写。加 -NoNicMsi 时不写。
#
# 切换分两步：
#   1. 本脚本关闭休眠，改好 UEFI 变量、启动配置与注册表，登记一次性启动任务，然后完整重启。
#   2. 重启后，启动任务以 -Finish 运行：读 ItsShimStatus 确认垫片实际状态与目标一致，再按目标开启休眠，
#      最后删除启动任务。
# 当在一种模式下休眠、在另一种模式下恢复时，启动管理器会拒绝休眠映像并冷启动，休眠前未保存的数据会丢失。
# 因此切换期间休眠与快速启动（HiberbootEnabled）始终关闭；确认垫片运行之后才开启休眠。
#
# 用法：
#   pwsh -File rock5t-mode.ps1                                   显示当前模式与各项设置
#   pwsh -File rock5t-mode.ps1 -Mode msi [-NoHibernate | -DisableSdController] [-NoNicMsi] [-NoRestart]
#   pwsh -File rock5t-mode.ps1 -Mode virt [-NoRestart]
#   pwsh -File rock5t-mode.ps1 -Finish                           由启动任务调用
# 第一次修改前，原值保存至同目录的 rock5t-mode-backup.json；日志写入 rock5t-mode.log。
# 依赖同目录的 uefivar.ps1。程序输出使用英文（避免 SSH 回传中文乱码）。
param(
  [ValidateSet('show', 'virt', 'msi')][string]$Mode = 'show',
  [switch]$NoHibernate,
  [switch]$DisableSdController,
  [switch]$NoNicMsi,
  [switch]$NoRestart,
  [switch]$Finish,
  [string]$SdId = 'ACPI\RKCPFE2C\0',
  [string]$NicPrefix = 'PCI\VEN_10EC&DEV_8125&'
)
$ErrorActionPreference = 'Stop'
$guid = '10f41c33-a468-42cd-85ee-7043213f73a3'
$uefivar = Join-Path $PSScriptRoot 'uefivar.ps1'
$taskName = 'rock5t-mode-finish'
$logFile = Join-Path $PSScriptRoot 'rock5t-mode.log'
$backupFile = Join-Path $PSScriptRoot 'rock5t-mode-backup.json'
$targetFile = Join-Path $PSScriptRoot 'rock5t-mode-target.json'
$regSm = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Power'
$regPower = 'HKLM:\SYSTEM\CurrentControlSet\Control\Power'
$regCrash = 'HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl'
$regDg = 'HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard'
# ItsShimStatus 状态码说明见 its-shim/README.md 的 11.1 ItsShimStatus。
$statusText = @{
  0 = 'install not run'; 1 = 'active'; 2 = 'disabled'; 3 = 'skipped after a shim panic'; 4 = 'invalid ItsShimMode'
  5 = 'MMU on at SEC'; 6 = 'not entered at EL2'; 7 = 'unknown boot core'; 8 = 'code outside the firmware volume'
  9 = 'DDR_MEM ATAG missing'; 10 = 'unexpected GIC'; 11 = 'EL2 tables did not fit'; 12 = 'ITS or LPIs already enabled'
}

function Write-ModeLog([string]$Text) {
  $line = '{0:yyyy-MM-dd HH:mm:ss} {1}' -f (Get-Date), $Text
  Add-Content -Path $logFile -Value $line -Encoding utf8
  $line
}

# 读一个 UEFI 变量，返回字节数组；变量不存在时返回 $null。
function Get-UefiBytes([string]$Name) {
  $out = "$(& $uefivar -Name $Name -Guid $guid 2>&1 | Select-Object -Last 1)"
  if ($out -match 'data=([0-9A-Fa-f ]+)$') {
    # 前置逗号让函数按数组原样返回；否则单字节的变量会被展开成一个标量。
    return , [byte[]]($Matches[1].Trim() -split '\s+' | ForEach-Object { [Convert]::ToByte($_, 16) })
  }
  return $null
}

# 垫片本次启动的状态：ItsShimStatus 第 4～7 字节是状态码，第 8～11 字节是 SEC 读到的 ItsShimMode。
function Get-ShimStatus {
  $b = Get-UefiBytes 'ItsShimStatus'
  if ($null -eq $b -or $b.Length -lt 16) { return [pscustomobject]@{ Code = -1; Text = 'ItsShimStatus missing (firmware without the shim)'; ModeRead = $null } }
  $code = [BitConverter]::ToInt32($b, 4)
  [pscustomobject]@{ Code = $code; Text = $statusText[$code]; ModeRead = [BitConverter]::ToUInt32($b, 8) }
}

function Get-RegValue([string]$Path, [string]$Name) {
  $p = Get-ItemProperty -Path $Path -Name $Name -ErrorAction SilentlyContinue
  if ($p) { return $p.$Name }
  return $null
}

function Invoke-BcdEdit([string[]]$BcdArgs) {
  $out = & bcdedit @BcdArgs 2>&1
  if ($LASTEXITCODE -ne 0) { throw "bcdedit $($BcdArgs -join ' ') failed ($LASTEXITCODE): $out" }
  return $out
}

function Get-HypervisorLaunchType {
  $line = Invoke-BcdEdit @('/enum', '{current}') | Select-String 'hypervisorlaunchtype'
  if ($line) { return ("$line" -split '\s+')[-1] }
  return '(not set)'
}

function Get-State {
  $shim = Get-ShimStatus
  $mode = Get-UefiBytes 'ItsShimMode'
  $sd = Get-PnpDevice -InstanceId $SdId -ErrorAction SilentlyContinue
  $dg = Get-CimInstance -Namespace root\Microsoft\Windows\DeviceGuard -ClassName Win32_DeviceGuard -ErrorAction SilentlyContinue
  [pscustomobject]@{
    ItsShimMode          = if ($null -ne $mode) { '0x{0:X2}' -f $mode[0] } else { '(absent)' }
    ShimStatus           = '{0} ({1})' -f $shim.Code, $shim.Text
    ShimCode             = $shim.Code
    HypervisorLaunchType = Get-HypervisorLaunchType
    HypervisorPresent    = (Get-CimInstance Win32_ComputerSystem).HypervisorPresent
    VbsStatus            = if ($dg) { $dg.VirtualizationBasedSecurityStatus } else { $null }
    VbsMandatory         = Get-RegValue $regDg 'Mandatory'
    HibernateEnabled     = Get-RegValue $regPower 'HibernateEnabled'
    HiberbootEnabled     = Get-RegValue $regSm 'HiberbootEnabled'
    PoFxWaitPowered      = Get-RegValue $regPower 'PoFxSystemIrpWaitForReportDevicePowered'
    ResumeCapable        = Get-RegValue $regCrash 'ResumeCapable'
    SdController         = if ($sd) { "$($sd.Status)" } else { '(absent)' }
    FinishTaskPending    = [bool](Get-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue)
  }
}

# 由实际状态推出当前模式。垫片运行即为 msi；垫片未运行且 hypervisor 在运行即为 virt。
function Get-ModeLabel($s) {
  if ($s.ShimCode -eq 1) { if ($s.HibernateEnabled -eq 1) { return 'msi (hibernation on)' } else { return 'msi (hibernation off)' } }
  if ($s.HypervisorPresent) { return 'virt' }
  return 'neither (shim not active, no hypervisor)'
}

function Show-State {
  $s = Get-State
  'mode: ' + (Get-ModeLabel $s)
  $s | Select-Object * -ExcludeProperty ShimCode | Format-List | Out-String -Width 200
  # PCIe 设备分到的消息中断（IRQ 号不小于 0x80000000 的为 MSI/MSI-X）
  $irqs = Get-CimInstance Win32_PnPAllocatedResource | Where-Object { $_.Antecedent.CimClass.CimClassName -eq 'Win32_IRQResource' }
  Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'PCI\VEN_*' -and $_.Class -ne 'System' } | ForEach-Object {
    $id = $_.InstanceId
    $mine = @($irqs | Where-Object { $_.Dependent.DeviceID -eq $id } | ForEach-Object { [uint32]$_.Antecedent.IRQNumber })
    $msi = @($mine | Where-Object { $_ -ge [uint32]2147483648 }).Count
    '{0}: irqs={1} msi={2}' -f $_.FriendlyName, $mine.Count, $msi
  }
  if (Test-Path $logFile) { 'last log lines:'; Get-Content $logFile -Tail 5 }
}

function Save-Backup {
  if (Test-Path $backupFile) { return }
  $s = Get-State
  $s | Select-Object ItsShimMode, HypervisorLaunchType, HibernateEnabled, HiberbootEnabled, PoFxWaitPowered, ResumeCapable, SdController |
    ConvertTo-Json | Set-Content -Path $backupFile -Encoding utf8
  Write-ModeLog "original values saved to $backupFile" | Out-Null
}

function Set-SdController([bool]$Enable) {
  $sd = Get-PnpDevice -InstanceId $SdId -ErrorAction SilentlyContinue
  if (-not $sd) { Write-ModeLog "SD controller $SdId not present"; return }
  # Windows 把 SD 卡槽控制器视为关键设备，不加 /force 会拒绝禁用；改动在重启后生效。
  $pnpArgs = if ($Enable) { @('/enable-device', $SdId) } else { @('/disable-device', $SdId, '/force') }
  $out = & pnputil @pnpArgs 2>&1
  $rc = $LASTEXITCODE
  # 3010：改动需要重启后生效。
  if ($rc -ne 0 -and $rc -ne 3010) { throw "pnputil $($pnpArgs -join ' ') failed ($rc): $out" }
  Write-ModeLog ("SD controller {0} (pnputil exit {1})" -f $(if ($Enable) { 'enabled' } else { 'disabled' }), $rc)
}

# 为匹配 -NicPrefix 的网卡写 MSISupported=1 并重启该设备，使驱动改用 MSI。已经是 1 的设备不动。
function Enable-NicMsi([string]$Prefix) {
  $nics = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like "$Prefix*" })
  if (-not $nics) { Write-ModeLog "finish: no NIC matching '$Prefix*' present"; return }
  foreach ($n in $nics) {
    $key = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($n.InstanceId)\Device Parameters\Interrupt Management\MessageSignaledInterruptProperties"
    $old = Get-RegValue $key 'MSISupported'
    if ($old -eq 1) { Write-ModeLog "finish: $($n.InstanceId) MSISupported already 1"; continue }
    # 注册表提供程序的 New-Item -Force 会清空已有的键，因此仅在键不存在时创建。
    if (-not (Test-Path -LiteralPath $key)) { New-Item -Path $key -Force | Out-Null }
    New-ItemProperty -LiteralPath $key -Name MSISupported -PropertyType DWord -Value 1 -Force | Out-Null
    $out = & pnputil /restart-device $n.InstanceId 2>&1
    $rc = $LASTEXITCODE
    Write-ModeLog ("finish: {0} MSISupported {1} -> 1; pnputil /restart-device exit {2}" -f $n.InstanceId, $(if ($null -eq $old) { '(absent)' } else { $old }), $rc)
    # 3010：设备要到下次重启才改用 MSI。
    if ($rc -ne 0 -and $rc -ne 3010) { Write-ModeLog "finish: pnputil output: $out" }
  }
}

function Set-Hibernation([bool]$On) {
  $out = powercfg /hibernate $(if ($On) { 'on' } else { 'off' }) 2>&1
  if ($LASTEXITCODE -ne 0) { throw "powercfg /hibernate failed: $out" }
  Write-ModeLog ("hibernation {0} (HibernateEnabled={1})" -f $(if ($On) { 'on' } else { 'off' }), (Get-RegValue $regPower 'HibernateEnabled'))
}

function Register-FinishTask {
  $pwsh = (Get-Command pwsh).Source
  $argStr = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Finish -SdId "{1}" -NicPrefix "{2}"' -f $PSCommandPath, $SdId, $NicPrefix
  $action = New-ScheduledTaskAction -Execute $pwsh -Argument $argStr
  $trigger = New-ScheduledTaskTrigger -AtStartup
  $trigger.Delay = 'PT1M'
  $principal = New-ScheduledTaskPrincipal -UserId 'SYSTEM' -LogonType ServiceAccount -RunLevel Highest
  Register-ScheduledTask -TaskName $taskName -Action $action -Trigger $trigger -Principal $principal -Force | Out-Null
  Write-ModeLog "one-time startup task $taskName registered"
}

function Invoke-Switch {
  $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
  if (-not $isAdmin) { throw 'run from an elevated shell' }
  if ((Get-ShimStatus).Code -lt 0) { throw 'ItsShimStatus not found: the firmware does not have the shim' }
  # 当 VBS 为强制模式（DeviceGuard\Mandatory=1）且垫片开启时，hypervisor 无法启动，Windows 无法进入系统。
  if ($Mode -eq 'msi' -and (Get-RegValue $regDg 'Mandatory') -eq 1) {
    throw 'DeviceGuard\Mandatory is 1: with the shim on, Windows will not boot. Clear it first.'
  }
  $hibernate = ($Mode -eq 'msi') -and -not $NoHibernate
  Save-Backup
  Write-ModeLog "switch to $Mode (hibernate=$hibernate)"
  Set-Hibernation $false
  Set-ItemProperty -Path $regSm -Name HiberbootEnabled -Value 0 -Type DWord
  if ($Mode -eq 'msi') {
    & $uefivar -Name ItsShimMode -Guid $guid -SetHex '01' -Attributes 7 | Select-Object -Last 1 | ForEach-Object { Write-ModeLog $_ }
    Invoke-BcdEdit @('/set', '{current}', 'hypervisorlaunchtype', 'off') | Out-Null
  } else {
    & $uefivar -Name ItsShimMode -Guid $guid -SetHex '00' -Attributes 7 | Select-Object -Last 1 | ForEach-Object { Write-ModeLog $_ }
    Invoke-BcdEdit @('/set', '{current}', 'hypervisorlaunchtype', 'auto') | Out-Null
  }
  Write-ModeLog ("hypervisorlaunchtype -> {0}" -f (Get-HypervisorLaunchType))
  if ($hibernate) {
    # 某些 NVMe 驱动仅支持一次转储模式初始化。ResumeCapable=0 避免系统为恢复准备崩溃转储栈；重启后生效。
    Set-ItemProperty -Path $regCrash -Name ResumeCapable -Value 0 -Type DWord
    Write-ModeLog 'CrashControl\ResumeCapable = 0'
    if ($DisableSdController) {
      Remove-ItemProperty -Path $regPower -Name PoFxSystemIrpWaitForReportDevicePowered -ErrorAction SilentlyContinue
      Set-SdController $false
    } else {
      # 内核在启动时读这个值，重启后生效。
      Set-ItemProperty -Path $regPower -Name PoFxSystemIrpWaitForReportDevicePowered -Value 0 -Type DWord
      Write-ModeLog 'Power\PoFxSystemIrpWaitForReportDevicePowered = 0'
      $sdDev = Get-PnpDevice -InstanceId $SdId -ErrorAction SilentlyContinue
      if ($sdDev -and $sdDev.Status -ne 'OK') { Set-SdController $true }
    }
  } else {
    Remove-ItemProperty -Path $regCrash -Name ResumeCapable -ErrorAction SilentlyContinue
    Remove-ItemProperty -Path $regPower -Name PoFxSystemIrpWaitForReportDevicePowered -ErrorAction SilentlyContinue
    Write-ModeLog 'CrashControl\ResumeCapable and Power\PoFxSystemIrpWaitForReportDevicePowered removed'
    $sdDev = Get-PnpDevice -InstanceId $SdId -ErrorAction SilentlyContinue
    if ($sdDev -and $sdDev.Status -ne 'OK') { Set-SdController $true }
  }
  @{ Mode = $Mode; Hibernate = $hibernate; NicMsi = ($Mode -eq 'msi') -and -not $NoNicMsi; NicPrefix = $NicPrefix; Time = (Get-Date).ToString('s') } |
    ConvertTo-Json | Set-Content -Path $targetFile -Encoding utf8
  Register-FinishTask
  if ($NoRestart) {
    Write-ModeLog 'not restarting (-NoRestart): restart (not shut down, not hibernate) to complete the switch'
  } else {
    Write-ModeLog 'restarting in 10 s'
    $out = & shutdown /r /t 10 /c "rock5t-mode: switching to $Mode" 2>&1
    if ($LASTEXITCODE -ne 0) { throw "shutdown /r failed ($LASTEXITCODE): $out" }
  }
}

function Invoke-Finish {
  try {
    if (-not (Test-Path $targetFile)) { Write-ModeLog 'finish: no target file, nothing to do'; return }
    $t = Get-Content $targetFile -Raw | ConvertFrom-Json
    $s = Get-State
    Write-ModeLog ("finish: target {0} (hibernate={1}); shim status {2}; hypervisor present {3}; SD {4}" -f $t.Mode, $t.Hibernate, $s.ShimStatus, $s.HypervisorPresent, $s.SdController)
    if ($t.Mode -eq 'msi') {
      if ($s.ShimCode -ne 1) {
        Write-ModeLog 'finish: the shim is not active, hibernation stays off'
      } else {
        if ($t.Hibernate) { Set-Hibernation $true }
        # 网卡这一步失败时只记日志，不影响模式切换本身。
        $pfx = if ($t.NicPrefix) { $t.NicPrefix } else { $NicPrefix }
        if ($t.NicMsi) { try { Enable-NicMsi $pfx } catch { Write-ModeLog "finish: setting NIC MSI failed: $_" } }
      }
    } elseif ($s.ShimCode -eq 1) {
      Write-ModeLog 'finish: target virt but the shim is active, hibernation stays off'
    }
    Write-ModeLog ('finish: mode now ' + (Get-ModeLabel (Get-State)))
    Remove-Item $targetFile -Force
  } finally {
    Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue
    Write-ModeLog "finish: task $taskName removed" | Out-Null
  }
}

if ($Finish) { Invoke-Finish; return }
if ($Mode -eq 'show') { Show-State; return }
Invoke-Switch
