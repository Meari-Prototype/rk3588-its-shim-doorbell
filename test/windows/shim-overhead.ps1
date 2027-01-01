#Requires -Version 7.0
# shim-overhead.ps1：对比 Windows 带与不带 EL2 垫片的微基准测试。默认固定在核 4（A76）上。
# 为缓存读测试在 %TEMP% 里写一个 64 MiB 的临时文件，结束后删除。
param([long]$Affinity = 0x10)
$ErrorActionPreference = 'Stop'
[Diagnostics.Process]::GetCurrentProcess().ProcessorAffinity = [IntPtr]$Affinity
Add-Type -TypeDefinition @'
using System; using System.Diagnostics; using System.IO; using System.Threading; using System.Runtime.InteropServices;
public static class Bench {
  public static double Cpu() {                       // integer mixing, no memory traffic: 300M iterations
    var sw = Stopwatch.StartNew(); ulong x = 88172645463325252UL;
    for (int i = 0; i < 300000000; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; }
    sw.Stop(); if (x == 42) Console.WriteLine(); return sw.Elapsed.TotalMilliseconds;
  }
  public static double Tlb() {                       // 1 GiB, one read per 4 KiB page in random order: 4M reads
    long size = 1L << 30; var a = new byte[size]; int pages = (int)(size >> 12);
    for (long p = 0; p < size; p += 4096) a[p] = 1;  // touch (commit) every page first
    var order = new int[pages]; for (int i = 0; i < pages; i++) order[i] = i;
    var r = new Random(7); for (int i = pages - 1; i > 0; i--) { int j = r.Next(i + 1); int t = order[i]; order[i] = order[j]; order[j] = t; }
    long s = 0; var sw = Stopwatch.StartNew();
    for (int k = 0; k < 4; k++) for (int i = 0; i < pages; i++) s += a[((long)order[i] << 12) + (k * 64)];
    sw.Stop(); if (s == 42) Console.WriteLine(); return sw.Elapsed.TotalMilliseconds;
  }
  public static double CachedRead(string path) {     // 4 KiB reads from the file cache: 500k system calls
    var buf = new byte[4096];
    using var h = File.OpenHandle(path, FileMode.Open, FileAccess.Read, FileShare.Read, FileOptions.None);
    long len = RandomAccess.GetLength(h); for (long o = 0; o < len; o += 4096) RandomAccess.Read(h, buf, o);   // warm
    var sw = Stopwatch.StartNew(); long off = 0;
    for (int i = 0; i < 500000; i++) { RandomAccess.Read(h, buf, off); off += 4096; if (off >= len) off = 0; }
    sw.Stop(); return sw.Elapsed.TotalMilliseconds;
  }
  public static double PingPong(int coreA, int coreB) { // 200k round trips between two threads on two cores
    var e1 = new AutoResetEvent(false); var e2 = new AutoResetEvent(false); int n = 200000;
    var t = new Thread(() => { SetAff(coreB); for (int i = 0; i < n; i++) { e1.WaitOne(); e2.Set(); } });
    t.Start(); SetAff(coreA); Thread.Sleep(100);
    var sw = Stopwatch.StartNew(); for (int i = 0; i < n; i++) { e1.Set(); e2.WaitOne(); } sw.Stop(); t.Join();
    return sw.Elapsed.TotalMilliseconds;
  }
  [DllImport("kernel32.dll")] static extern IntPtr GetCurrentThread();
  [DllImport("kernel32.dll")] static extern UIntPtr SetThreadAffinityMask(IntPtr h, UIntPtr m);
  static void SetAff(int core) { SetThreadAffinityMask(GetCurrentThread(), (UIntPtr)(1UL << core)); }
}
'@
$f = Join-Path $env:TEMP 'rk3588-its-shim-doorbell-cached.bin'
$fs = [IO.File]::Create($f); $fs.SetLength(64MB); $fs.Dispose()
try {
  $res = [ordered]@{}
  foreach ($k in 1..3) {
    $res["cpu$k"] = [Bench]::Cpu(); $res["tlb$k"] = [Bench]::Tlb(); $res["read$k"] = [Bench]::CachedRead($f)
    $res["ping-same-cluster$k"] = [Bench]::PingPong(4, 5); $res["ping-cross-cluster$k"] = [Bench]::PingPong(4, 0)
  }
} finally { Remove-Item $f -Force }
foreach ($t in 'cpu', 'tlb', 'read', 'ping-same-cluster', 'ping-cross-cluster') {
  $v = 1..3 | ForEach-Object { $res["$t$_"] }
  '{0,-19} {1}   median {2,8:N1} ms' -f $t, (($v | ForEach-Object { '{0,8:N1}' -f $_ }) -join ''), (($v | Sort-Object)[1])
}
