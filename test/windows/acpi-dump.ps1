# acpi-dump.ps1：只读。把固件交给 Windows 的 ACPI 表（GetSystemFirmwareTable 'ACPI'）
# 存成原始文件，供宿主机上 "iasl -d" 使用。
#   pwsh -File acpi-dump.ps1 [-OutDir <目录，默认脚本旁的 acpi\>] [-Tables MCFG,IORT,APIC,FACP,DSDT,GTDT,DBG2,SPCR]
param(
  [string]$OutDir = (Join-Path $PSScriptRoot 'acpi'),
  [string[]]$Tables = @('MCFG', 'IORT', 'APIC', 'FACP', 'GTDT', 'DSDT')
)
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices; using System.Text;
public static class FwTableDump {
  [DllImport("kernel32.dll", SetLastError = true)]
  static extern uint GetSystemFirmwareTable(uint provider, uint id, byte[] buf, uint size);
  public static byte[] Get(string sig) {
    if (string.IsNullOrEmpty(sig) || sig.Length != 4)
      throw new ArgumentException("ACPI table signature must be exactly 4 ASCII characters: " + sig);
    uint id = BitConverter.ToUInt32(Encoding.ASCII.GetBytes(sig), 0);
    uint n = GetSystemFirmwareTable(0x41435049, id, null, 0);
    if (n == 0) return null;
    var b = new byte[n];
    uint got = GetSystemFirmwareTable(0x41435049, id, b, n);
    if (got == 0 || got > n) return null;
    if (got < n) Array.Resize(ref b, (int)got);
    return b;
  }
}
'@
$Tables = @($Tables | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
foreach ($t in $Tables) {
  if ($t -notmatch '^[ -~]{4}$') { throw "Invalid ACPI table signature (expected 4 ASCII characters): '$t'" }
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
foreach ($t in $Tables) {
  $b = [FwTableDump]::Get($t)
  if ($null -eq $b) { '{0}: not present' -f $t; continue }
  $f = Join-Path $OutDir ('{0}.dat' -f $t.ToLower())
  [IO.File]::WriteAllBytes($f, $b)
  $sum = 0; foreach ($x in $b) { $sum = ($sum + $x) -band 0xFF }
  '{0}: {1} bytes, checksum {2}, -> {3}' -f $t, $b.Length, ($(if ($sum -eq 0) { 'ok' } else { 'BAD' })), $f
}
