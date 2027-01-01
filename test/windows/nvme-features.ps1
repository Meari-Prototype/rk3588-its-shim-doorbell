#Requires -Version 7.0
# nvme-features.ps1：rk3588-its-shim-doorbell。只读：经 IOCTL_STORAGE_QUERY_PROPERTY（StorageDeviceProtocolSpecificProperty，
# NVMeDataTypeFeature）做 NVMe Get Features：07h 队列数，08h 中断合并，09h 向量 0-8 的中断向量配置。
# 打印每次完成的 DW0。
param([int]$Drive = 0)
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices; using Microsoft.Win32.SafeHandles;
public static class NvmeFeat {
  [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern SafeFileHandle CreateFile(string n, uint a, uint s, IntPtr sa, uint c, uint f, IntPtr t);
  [DllImport("kernel32.dll", SetLastError = true)]
  static extern bool DeviceIoControl(SafeFileHandle h, uint code, byte[] inb, int inl, byte[] outb, int outl, out int ret, IntPtr ov);
  public static string Get(int drive, uint feature, uint sub) {
    using var h = CreateFile(@"\\.\PhysicalDrive" + drive, 0xC0000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
    if (h.IsInvalid) return "open failed " + Marshal.GetLastWin32Error();
    int dataLen = 4096, hdr = 8, psd = 40;
    var buf = new byte[hdr + psd + dataLen];
    BitConverter.GetBytes(50).CopyTo(buf, 0);           // StorageDeviceProtocolSpecificProperty
    BitConverter.GetBytes(0).CopyTo(buf, 4);            // PropertyStandardQuery
    BitConverter.GetBytes(3).CopyTo(buf, 8);            // ProtocolTypeNvme
    BitConverter.GetBytes(3u).CopyTo(buf, 12);          // NVMeDataTypeFeature
    BitConverter.GetBytes(feature).CopyTo(buf, 16);     // ProtocolDataRequestValue
    BitConverter.GetBytes(sub).CopyTo(buf, 20);         // ProtocolDataRequestSubValue (CDW11)
    BitConverter.GetBytes((uint)psd).CopyTo(buf, 24);   // ProtocolDataOffset
    BitConverter.GetBytes((uint)dataLen).CopyTo(buf, 28); // ProtocolDataLength
    if (!DeviceIoControl(h, 0x2D1400, buf, buf.Length, buf, buf.Length, out int ret, IntPtr.Zero))
      return "ioctl failed " + Marshal.GetLastWin32Error();
    return "0x" + BitConverter.ToUInt32(buf, 8 + 24).ToString("X8");   // descriptor: Version, Size, then the data, FixedProtocolReturnData at +24
  }
}
'@
$q = [NvmeFeat]::Get($Drive, 7, 0)
'07h number of queues   DW0 {0}' -f $q
if ($q -like '0x*') { $v = [Convert]::ToUInt32($q.Substring(2), 16); '    granted: {0} submission, {1} completion I/O queues' -f (($v -band 0xFFFF) + 1), (($v -shr 16) + 1) }
$c = [NvmeFeat]::Get($Drive, 8, 0)
'08h interrupt coalescing DW0 {0}' -f $c
if ($c -like '0x*') { $v = [Convert]::ToUInt32($c.Substring(2), 16); '    aggregation threshold {0} entries, aggregation time {1} x 100 us' -f (($v -band 0xFF) + 1), (($v -shr 8) -band 0xFF) }
foreach ($iv in 0..8) {
  $r = [NvmeFeat]::Get($Drive, 9, [uint32]$iv)
  if ($r -like '0x*') { $v = [Convert]::ToUInt32($r.Substring(2), 16); '09h vector {0}: DW0 {1} (coalescing disable CD={2})' -f $iv, $r, (($v -shr 16) -band 1) } else { '09h vector {0}: {1}' -f $iv, $r }
}
