# acpi-msi-tables.ps1：只读。读固件交给 Windows 的 MCFG、IORT、MADT 和 FADT
# （GetSystemFirmwareTable），打印 ECAM 窗口、IORT 的 ID 映射和 MADT 的 GIC ITS 结构。
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices; using System.Text;
public static class FwTable {
  [DllImport("kernel32.dll", SetLastError = true)]
  static extern uint GetSystemFirmwareTable(uint provider, uint id, byte[] buf, uint size);
  public static byte[] Get(string sig) {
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
function U8($b, $o) { [uint32]$b[$o] }
function U16($b, $o) { [BitConverter]::ToUInt16($b, $o) }
function U32($b, $o) { [BitConverter]::ToUInt32($b, $o) }
function U64($b, $o) { [BitConverter]::ToUInt64($b, $o) }
function Hdr($b) {
  '{0} rev {1} len {2} oem "{3}" "{4}"' -f [Text.Encoding]::ASCII.GetString($b, 0, 4), $b[8], (U32 $b 4),
    [Text.Encoding]::ASCII.GetString($b, 10, 6).Trim([char]0, ' '), [Text.Encoding]::ASCII.GetString($b, 16, 8).Trim([char]0, ' ')
}

$m = [FwTable]::Get('MCFG')
if ($null -ne $m -and $m.Length -ge 44) {
  '== ' + (Hdr $m)
  for ($o = 44; $o + 16 -le $m.Length; $o += 16) {
    $base = U64 $m $o; $seg = U16 $m ($o + 8); $sb = U8 $m ($o + 10); $eb = U8 $m ($o + 11)
    '  segment {0}  buses {1}-{2}  base 0x{3:X}  (+0x{4:X} past the 1MB bus boundary: device {5})' -f $seg, $sb, $eb, $base, ($base -band 0xFFFFF), (($base -band 0xFFFFF) -shr 15)
  }
} else {
  '== no MCFG'
}

$i = [FwTable]::Get('IORT')
if ($null -ne $i -and $i.Length -ge 44) {
  '== ' + (Hdr $i)
  $nodes = U32 $i 36; $off = U32 $i 40
  for ($k = 0; $k -lt $nodes -and $off + 4 -le $i.Length; $k++) {
    $type = $i[$off]; $len = U16 $i ($off + 1)
    if ($len -lt 4 -or $off + $len -gt $i.Length) {
      '  node @0x{0:X}: truncated (len={1})' -f $off, $len
      break
    }
    if ($type -eq 0 -and $off + 20 -le $i.Length) {
      $cnt = U32 $i ($off + 16)
      $ids = if ($cnt -gt 0) {
        0..($cnt - 1) | Where-Object { $off + 20 + 4 * $_ + 4 -le $i.Length } | ForEach-Object { U32 $i ($off + 20 + 4 * $_) }
      } else { @() }
      '  node @0x{0:X}: ITS group, ITS ids: {1}' -f $off, ($(if ($ids) { $ids -join ',' } else { '(none)' }))
    } elseif ($type -eq 2 -and $off + 32 -le $i.Length) {
      $nmap = U32 $i ($off + 8); $mref = U32 $i ($off + 12)
      $maps = for ($j = 0; $j -lt $nmap; $j++) {
        $mo = $off + $mref + 20 * $j
        if ($mo + 20 -gt $i.Length) { break }
        'in 0x{0:X4}+{1} -> out 0x{2:X4} @0x{3:X}' -f (U32 $i $mo), ((U32 $i ($mo + 4)) + 1), (U32 $i ($mo + 8)), (U32 $i ($mo + 12))
      }
      '  node @0x{0:X}: root complex, segment {1}: {2}' -f $off, (U32 $i ($off + 28)), ($maps -join '; ')
    } else {
      '  node @0x{0:X}: type {1}' -f $off, $type
    }
    $off += $len
  }
} else {
  '== no IORT'
}

$a = [FwTable]::Get('APIC')
if ($null -ne $a -and $a.Length -ge 44) {
  '== ' + (Hdr $a)
  for ($o = 44; $o + 2 -le $a.Length; ) {
    $t = $a[$o]; $l = $a[$o + 1]; if ($l -eq 0 -or $o + $l -gt $a.Length) { break }
    if ($t -eq 0x0F -and $l -ge 16) { '  GIC ITS id {0} base 0x{1:X}' -f (U32 $a ($o + 4)), (U64 $a ($o + 8)) }
    $o += $l
  }
} else {
  '== no APIC'
}

$f = [FwTable]::Get('FACP')
if ($null -ne $f -and $f.Length -ge 131) {
  '== FADT ARM boot flags 0x{0:X} (bit2 PSCI_USE_HVC, ... ) IA-PC boot arch 0x{1:X} (bit3 MSI not supported)' -f (U16 $f 129), (U16 $f 109)
} elseif ($null -ne $f) {
  '== FACP too short ({0} bytes, need >= 131)' -f $f.Length
} else {
  '== no FACP'
}
