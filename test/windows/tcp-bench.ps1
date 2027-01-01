#Requires -Version 7.0
# tcp-bench.ps1：原始 TCP 吞吐量，板子一端（PowerShell 7）。在 -Port 上监听，接受宿主机
# （test/host/tcp-bench.py）的 -Streams 个连接，然后要么一直接收到宿主机关闭（-Mode recv），要么发送 -Seconds 秒
# （-Mode send）。打印吞吐量，以及传输期间的 CPU、中断和 DPC 负载，由 Win32_PerfRawData_Counters_ProcessorInformation
# 的两次原始采样算出（按核；不受本地化影响，不需要格式化计数器的预热），外加每个核的中断 + DPC 时间，用来看网卡的
# 中断在哪里处理。
# 需要为该端口建一条入站防火墙规则（fw-tcpbench.ps1）；不改别的。
param([int]$Port = 5201, [int]$Streams = 4, [ValidateSet('recv', 'send')][string]$Mode = 'recv', [int]$Seconds = 20,
      [int]$AcceptTimeout = 60)
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @'
using System; using System.Net; using System.Net.Sockets; using System.Threading;
public static class TcpBench {
  public static Socket[] Accept(int port, int streams, int timeoutSec) {
    var l = new TcpListener(IPAddress.Any, port);
    l.Start();
    var socks = new Socket[streams];
    var until = DateTime.UtcNow.AddSeconds(timeoutSec);
    for (int i = 0; i < streams; i++) {
      while (!l.Pending()) { if (DateTime.UtcNow > until) { l.Stop(); throw new TimeoutException("no connection " + i); } Thread.Sleep(20); }
      socks[i] = l.AcceptSocket();
    }
    l.Stop();
    return socks;
  }
  public static long Transfer(Socket[] socks, bool send, int seconds) {
    long total = 0;
    var ths = new Thread[socks.Length];
    var deadline = DateTime.UtcNow.AddSeconds(seconds);
    for (int i = 0; i < socks.Length; i++) {
      var s = socks[i];
      ths[i] = new Thread(() => {
        var buf = new byte[1 << 20]; long n = 0;
        try {
          if (send) { while (DateTime.UtcNow < deadline) n += s.Send(buf); s.Shutdown(SocketShutdown.Send); while (s.Receive(buf) > 0) { } }
          else { int r; while ((r = s.Receive(buf)) > 0) n += r; }
        } catch (SocketException) { }
        s.Close();
        Interlocked.Add(ref total, n);
      });
      ths[i].Start();
    }
    foreach (var t in ths) t.Join();
    return total;
  }
}
'@
function Get-Raw { @(Get-CimInstance Win32_PerfRawData_Counters_ProcessorInformation | Where-Object Name -notmatch '_Total') }
$socks = [TcpBench]::Accept($Port, $Streams, $AcceptTimeout)
$a = Get-Raw
$sw = [Diagnostics.Stopwatch]::StartNew()
$bytes = [TcpBench]::Transfer($socks, $Mode -eq 'send', $Seconds)
$sw.Stop()
$b = Get-Raw
$busy = 0.0; $intr = 0.0; $dpc = 0.0; $ints = 0.0; $per = @()
foreach ($x in $a) {
  $y = $b | Where-Object Name -eq $x.Name
  $dt = [double]($y.Timestamp_Sys100NS - $x.Timestamp_Sys100NS)
  $c = 100.0 * (1 - ($y.PercentProcessorTime - $x.PercentProcessorTime) / $dt)
  $i = 100.0 * ($y.PercentInterruptTime - $x.PercentInterruptTime) / $dt
  $d = 100.0 * ($y.PercentDPCTime - $x.PercentDPCTime) / $dt
  $busy += $c; $intr += $i; $dpc += $d
  $ints += ($y.InterruptsPersec - $x.InterruptsPersec) / (($y.Timestamp_PerfTime - $x.Timestamp_PerfTime) / [double]$y.Frequency_PerfTime)
  $per += '{0}:{1:N0}%' -f $x.Name, ($i + $d)
}
$n = $a.Count
'board {0}, {1} streams: {2:N0} MB in {3:N1} s = {4:N1} MB/s ({5:N0} Mbit/s) | CPU {6:N1}%  interrupt {7:N1}%  DPC {8:N1}%  {9:N0} interrupts/s' -f `
  $Mode, $Streams, ($bytes / 1MB), $sw.Elapsed.TotalSeconds, ($bytes / 1MB / $sw.Elapsed.TotalSeconds), ($bytes * 8 / 1e6 / $sw.Elapsed.TotalSeconds),
  ($busy / $n), ($intr / $n), ($dpc / $n), $ints
'  interrupt+DPC per core: ' + ($per -join '  ')
