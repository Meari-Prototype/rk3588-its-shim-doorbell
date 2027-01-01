# uefivar.ps1：在 Windows 里读或写一个 UEFI 变量（需要提升权限的 shell；使用 SeSystemEnvironmentPrivilege）。
#   uefivar.ps1 -Name AcpiPcieEcamCompatMode -Guid 10f41c33-a468-42cd-85ee-7043213f73a3            # 读，打印十六进制
#   uefivar.ps1 -Name AcpiPcieEcamCompatMode -Guid 10f41c33-a468-42cd-85ee-7043213f73a3 -SetUInt32 1
#   -SetHex "01 00 00 00" 或 "01000000" 写原始字节。属性默认为 NV|BS|RT（7）。
[CmdletBinding(DefaultParameterSetName = 'read')]
param(
  [Parameter(Mandatory, ParameterSetName = 'read')][Parameter(Mandatory, ParameterSetName = 'u32')][Parameter(Mandatory, ParameterSetName = 'hex')][string]$Name,
  [Parameter(Mandatory, ParameterSetName = 'read')][Parameter(Mandatory, ParameterSetName = 'u32')][Parameter(Mandatory, ParameterSetName = 'hex')][string]$Guid,
  [Parameter(Mandatory, ParameterSetName = 'u32')][uint32]$SetUInt32,
  [Parameter(Mandatory, ParameterSetName = 'hex')][string]$SetHex,
  [Parameter(ParameterSetName = 'read')][Parameter(ParameterSetName = 'u32')][Parameter(ParameterSetName = 'hex')][uint32]$Attributes = 7
)
$ErrorActionPreference = 'Stop'
Add-Type -Namespace Rk3588 -Name Uefi -MemberDefinition @'
[DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
public static extern uint GetFirmwareEnvironmentVariableExW(string lpName, string lpGuid, byte[] pBuffer, uint nSize, out uint pdwAttributes);
[DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
public static extern bool SetFirmwareEnvironmentVariableExW(string lpName, string lpGuid, byte[] pValue, uint nSize, uint dwAttributes);
[DllImport("advapi32.dll", SetLastError = true)]
public static extern bool OpenProcessToken(IntPtr h, uint access, out IntPtr token);
[DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
public static extern bool LookupPrivilegeValueW(string sys, string name, out long luid);
[StructLayout(LayoutKind.Sequential, Pack = 4)]
public struct TP { public uint Count; public long Luid; public uint Attr; }
[DllImport("advapi32.dll", SetLastError = true)]
public static extern bool AdjustTokenPrivileges(IntPtr token, bool disableAll, ref TP newState, uint len, IntPtr prev, IntPtr retLen);
[DllImport("kernel32.dll", SetLastError = true)]
public static extern bool CloseHandle(IntPtr h);
[DllImport("kernel32.dll")]
public static extern IntPtr GetCurrentProcess();
'@
$tok = [IntPtr]::Zero
try {
  if (-not [Rk3588.Uefi]::OpenProcessToken([Rk3588.Uefi]::GetCurrentProcess(), 0x28, [ref]$tok)) {
    throw "OpenProcessToken failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
  }
  $luid = 0L
  if (-not [Rk3588.Uefi]::LookupPrivilegeValueW($null, 'SeSystemEnvironmentPrivilege', [ref]$luid)) {
    throw "LookupPrivilegeValueW failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
  }
  $tp = New-Object Rk3588.Uefi+TP; $tp.Count = 1; $tp.Luid = $luid; $tp.Attr = 2
  $ok = [Rk3588.Uefi]::AdjustTokenPrivileges($tok, $false, [ref]$tp, 0, [IntPtr]::Zero, [IntPtr]::Zero)
  $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
  if (-not $ok) { throw "AdjustTokenPrivileges failed: $err" }
  if ($err -eq 1300) { throw 'SeSystemEnvironmentPrivilege not assigned (ERROR_NOT_ALL_ASSIGNED / 1300); run from an elevated shell' }
  if ($err -ne 0) { throw "AdjustTokenPrivileges error: $err" }
} finally {
  if ($tok -ne [IntPtr]::Zero) { [void][Rk3588.Uefi]::CloseHandle($tok) }
}
$g = '{' + $Guid.Trim('{', '}') + '}'
function Read-Var {
  $size = 1024
  while ($size -le 65536) {
    $buf = New-Object byte[] $size; $attr = 0
    $n = [Rk3588.Uefi]::GetFirmwareEnvironmentVariableExW($Name, $g, $buf, $buf.Length, [ref]$attr)
    if ($n -gt 0) {
      "read ${Name}: attr=0x{0:X} len={1} data={2}" -f $attr, $n, (($buf[0..($n - 1)] | ForEach-Object { '{0:X2}' -f $_ }) -join ' ')
      return
    }
    $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
    if ($err -eq 122 -and $size -lt 65536) { $size *= 2; continue }  # ERROR_INSUFFICIENT_BUFFER
    "read ${Name}: error $err"
    return
  }
}
function Parse-HexBytes([string]$hex) {
  $trimmed = $hex.Trim()
  if ($trimmed -match '\s') {
    return [byte[]]($trimmed -split '\s+' | Where-Object { $_ } | ForEach-Object {
      if ($_ -notmatch '^[0-9A-Fa-f]{1,2}$') { throw "invalid hex byte '$_'" }
      [Convert]::ToByte($_, 16)
    })
  }
  if ($trimmed.Length -eq 0 -or ($trimmed.Length % 2) -ne 0 -or $trimmed -notmatch '^[0-9A-Fa-f]+$') {
    throw "invalid hex string '$hex' (expected even-length hex digits or space-separated bytes)"
  }
  $out = New-Object byte[] ($trimmed.Length / 2)
  for ($i = 0; $i -lt $trimmed.Length; $i += 2) {
    $out[$i / 2] = [Convert]::ToByte($trimmed.Substring($i, 2), 16)
  }
  return $out
}
Read-Var
if ($PSCmdlet.ParameterSetName -ne 'read') {
  $data = if ($PSCmdlet.ParameterSetName -eq 'u32') { [BitConverter]::GetBytes($SetUInt32) } else { Parse-HexBytes $SetHex }
  if (-not [Rk3588.Uefi]::SetFirmwareEnvironmentVariableExW($Name, $g, $data, $data.Length, $Attributes)) {
    throw "SetFirmwareEnvironmentVariableEx failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
  }
  Read-Var
}
