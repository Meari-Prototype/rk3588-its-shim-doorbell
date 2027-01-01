#Requires -Version 7.0
# nvme-iops.ps1：对指定文件或目录做随机读（FILE_FLAG_NO_BUFFERING，4 KiB 对齐缓冲区），每个线程一个未完成的读，
# 持续 -Seconds 秒。打印 IOPS 以及期间采样的系统 CPU、中断和 DPC 负载
# （Win32_PerfFormattedData_Counters_ProcessorInformation，不受本地化影响）。
# 默认不扫描个人目录：未指定 -FilePath 或 -Roots 时在 %TEMP% 创建临时测试文件（默认 256 MiB）并在结束时清理。
param(
  [string[]]$FilePath = @(),
  [string[]]$Roots = @(),
  [int]$Files = 4,
  [int]$TempSizeMB = 256,
  [int]$Threads = 16,
  [int]$BlockKB = 4,
  [int]$Seconds = 15,
  [long]$Affinity = 0
)
$ErrorActionPreference = 'Stop'
if ($Seconds -lt 1) { throw '-Seconds must be >= 1' }
if ($Threads -lt 1) { throw '-Threads must be >= 1' }
if ($BlockKB -lt 4 -or ($BlockKB % 4) -ne 0) { throw '-BlockKB must be a positive multiple of 4' }
if ($Affinity) { [Diagnostics.Process]::GetCurrentProcess().ProcessorAffinity = [IntPtr]$Affinity }   # 例如 0xF0 = 核 4-7

$tempFile = $null
$targetPaths = @()
if ($FilePath) {
  $targetPaths = @($FilePath | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
  foreach ($p in $targetPaths) { if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { throw "file not found: $p" } }
} elseif ($Roots) {
  $Roots = @($Roots | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
  $pick = foreach ($r in $Roots) { Get-ChildItem -LiteralPath $r -Recurse -File -ErrorAction SilentlyContinue | Where-Object Length -gt 512MB }
  $pick = @($pick | Sort-Object Length -Descending | Select-Object -First $Files)
  if (-not $pick) { 'no large files found under specified -Roots'; exit 1 }
  $targetPaths = @($pick.FullName)
} else {
  if ($TempSizeMB -lt 16) { throw '-TempSizeMB must be >= 16' }
  $tempFile = Join-Path $env:TEMP ("nvme-iops-temp-$PID.bin")
  $fs = [IO.File]::Create($tempFile)
  try {
    $fs.SetLength([long]$TempSizeMB * 1MB)
    $chunk = [byte[]]::new(1MB)
    (New-Object Random 1).NextBytes($chunk)
    for ($m = 0; $m -lt $TempSizeMB; $m++) { $fs.Write($chunk, 0, $chunk.Length) }
    $fs.Flush($true)
  } finally {
    $fs.Dispose()
  }
  $targetPaths = @($tempFile)
}

Add-Type -TypeDefinition @'
using System; using System.IO; using System.Threading; using System.Runtime.InteropServices;
public static class RandRead {
  public static long Run(string[] paths, int threads, int block, int seconds) {
    long total = 0; var list = new Thread[threads]; long stopAt = Environment.TickCount64 + seconds * 1000L;
    for (int t = 0; t < threads; t++) {
      string path = paths[t % paths.Length]; int seed = 1000 + t;
      list[t] = new Thread(() => {
        using var h = File.OpenHandle(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite, (FileOptions)0x20000000);
        long blocks = RandomAccess.GetLength(h) / block;
        if (blocks <= 0) throw new InvalidOperationException("file smaller than block size: " + path);
        byte[] arr = GC.AllocateArray<byte>(block + 4096, pinned: true);
        long addr = (long)Marshal.UnsafeAddrOfPinnedArrayElement(arr, 0);
        int off = (int)((4096 - (addr & 4095)) & 4095);
        var rnd = new Random(seed); long n = 0;
        while (Environment.TickCount64 < stopAt) { RandomAccess.Read(h, new Span<byte>(arr, off, block), rnd.NextInt64(blocks) * block); n++; }
        Interlocked.Add(ref total, n);
      });
      list[t].Start();
    }
    foreach (var th in list) th.Join();
    return total;
  }
}
'@

try {
  $sampler = $null
  if ($Seconds -gt 3) {
    $sampler = Start-ThreadJob -ArgumentList $Seconds -ScriptBlock {
      param($s)
      Start-Sleep 2
      $n = $s - 3
      for ($i = 0; $i -lt $n; $i++) {
        Get-CimInstance Win32_PerfFormattedData_Counters_ProcessorInformation -Filter "Name='_Total'" |
          Select-Object PercentProcessorTime, PercentInterruptTime, PercentDPCTime, InterruptsPersec
        Start-Sleep 1
      }
    }
  }
  $sw = [Diagnostics.Stopwatch]::StartNew()
  $n = [RandRead]::Run([string[]]$targetPaths, $Threads, $BlockKB * 1KB, $Seconds)
  $sw.Stop()
  $raw = if ($sampler) { @($sampler | Wait-Job | Receive-Job) } else { @() }
  $s = if ($raw.Count -gt 1) { @($raw | Select-Object -Skip 1) } else { $raw }
  $cpu = if ($s.Count -gt 0) { '{0:N0}%' -f ($s | Measure-Object PercentProcessorTime -Average).Average } else { 'n/a' }
  $intr = if ($s.Count -gt 0) { '{0:N1}%' -f ($s | Measure-Object PercentInterruptTime -Average).Average } else { 'n/a' }
  $dpc = if ($s.Count -gt 0) { '{0:N1}%' -f ($s | Measure-Object PercentDPCTime -Average).Average } else { 'n/a' }
  $irqs = if ($s.Count -gt 0) { '{0:N0}' -f ($s | Measure-Object InterruptsPersec -Average).Average } else { 'n/a' }
  '{0,2} threads, {1} KiB random{8}: {2,7:N0} IOPS {3,5:N0} MB/s | CPU {4}  interrupt {5}  DPC {6}  {7} interrupts/s' -f $Threads, $BlockKB,
    ($n / $sw.Elapsed.TotalSeconds), ($n * $BlockKB / 1KB / $sw.Elapsed.TotalSeconds),
    $cpu, $intr, $dpc, $irqs,
    $(if ($Affinity) { ' (affinity 0x{0:X})' -f $Affinity } else { '' })
} finally {
  if ($tempFile -and (Test-Path -LiteralPath $tempFile)) {
    Remove-Item -LiteralPath $tempFile -Force -ErrorAction SilentlyContinue
  }
}
