# drivers.ps1：列出本次启动的内核模式模块及其基址、大小和文件，以便把垫片记录的地址
# （State->Rejected 里的 ELR_EL2，之后在 Armbian 上用 shimstat.py --prev 读出）对应到模块和偏移。以管理员运行；
# 会为自己启用 SeDebugPrivilege（Windows 11 24H2 及以后仅向持有该特权的调用者返回内核地址）。输出：基址、结束、
# 大小、名字、路径，按基址排序。
# 用法：pwsh -File drivers.ps1 [-Find 0xADDR,0xADDR...]
param([string[]]$Find = @())
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
public static class Drv {
  [DllImport("psapi.dll", SetLastError = true)] public static extern bool EnumDeviceDrivers([Out] UIntPtr[] a, uint cb, out uint needed);
  [DllImport("psapi.dll", CharSet = CharSet.Unicode)] public static extern uint GetDeviceDriverBaseNameW(UIntPtr b, StringBuilder s, uint n);
  [DllImport("psapi.dll", CharSet = CharSet.Unicode)] public static extern uint GetDeviceDriverFileNameW(UIntPtr b, StringBuilder s, uint n);
  public static ulong ReadImageSize(string path) {
    using (var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
    using (var br = new BinaryReader(fs)) {
      if (fs.Length < 0x40 || br.ReadUInt16() != 0x5A4D) return 0; // MZ
      fs.Seek(0x3C, SeekOrigin.Begin);
      uint pe = br.ReadUInt32();
      if (pe + 24 + 60 > fs.Length) return 0;
      fs.Seek(pe, SeekOrigin.Begin);
      if (br.ReadUInt32() != 0x00004550) return 0; // PE\0\0
      fs.Seek(pe + 24 + 56, SeekOrigin.Begin);     // OptionalHeader.SizeOfImage（PE32 与 PE32+ 同在 +56）
      return br.ReadUInt32();
    }
  }
}
'@
[System.Diagnostics.Process]::EnterDebugMode()
$needed = [uint32]0
if (-not [Drv]::EnumDeviceDrivers($null, 0, [ref]$needed) -or $needed -eq 0) {
  throw "EnumDeviceDrivers size query failed (error $([Runtime.InteropServices.Marshal]::GetLastWin32Error())); run as Administrator"
}
$a = New-Object UIntPtr[] ([int]($needed / [UIntPtr]::Size))
$needed2 = [uint32]0
if (-not [Drv]::EnumDeviceDrivers($a, $needed, [ref]$needed2)) {
  throw "EnumDeviceDrivers failed (error $([Runtime.InteropServices.Marshal]::GetLastWin32Error()))"
}
$count = [int]([Math]::Min($a.Length, [int]($needed2 / [UIntPtr]::Size)))
$rows = for ($idx = 0; $idx -lt $count; $idx++) {
  $b = $a[$idx]
  $n = New-Object System.Text.StringBuilder 260
  $f = New-Object System.Text.StringBuilder 520
  [Drv]::GetDeviceDriverBaseNameW($b, $n, 260) | Out-Null
  [Drv]::GetDeviceDriverFileNameW($b, $f, 520) | Out-Null
  $path = $f.ToString() -replace '^\\SystemRoot', $env:SystemRoot -replace '^\\\?\?\\', ''
  $size = [uint64]0
  try { $size = [Drv]::ReadImageSize($path) } catch {}
  [pscustomobject]@{ Base = [UInt64]$b.ToUInt64(); Size = $size; Name = $n.ToString(); Path = $path }
}
$rows = @($rows | Sort-Object Base)
if ($rows.Count -eq 0) { throw 'no kernel modules returned (run as Administrator)' }
'modules: {0}; lowest base 0x{1:x}' -f $rows.Count, $rows[0].Base
foreach ($r in $rows) { '0x{0:x16} 0x{1:x16} {2,9} {3} {4}' -f $r.Base, ($r.Base + $r.Size), $r.Size, $r.Name, $r.Path }
$Find = @($Find | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
foreach ($x in $Find) {
  $v = [UInt64]::Parse(($x -replace '^0x', ''), 'HexNumber')
  $m = $rows | Where-Object { $_.Base -le $v -and $v -lt ($_.Base + $_.Size) } | Select-Object -First 1
  if ($m) { 'FIND 0x{0:x} = {1} + 0x{2:x} (base 0x{3:x}, size 0x{4:x})' -f $v, $m.Name, ($v - $m.Base), $m.Base, $m.Size }
  else { 'FIND 0x{0:x}: in no listed module' -f $v }
}
