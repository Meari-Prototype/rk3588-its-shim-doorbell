#Requires -Version 7.0
# nvme-readtest.ps1：以 FILE_FLAG_NO_BUFFERING、1 MiB 块并发顺序读测试文件，打印汇总吞吐量（MB/s）。
# 默认不扫描个人目录：未指定 -FilePath 或 -Roots 时在 %TEMP% 创建临时测试文件（默认 256 MiB）并在结束时清理。
param(
  [string[]]$FilePath = @(),
  [string[]]$Roots = @(),
  [int]$Files = 4,
  [int]$TempSizeMB = 256,
  [long]$CapMB = 2048
)
$ErrorActionPreference = 'Stop'
if ($CapMB -lt 1) { throw '-CapMB must be >= 1' }

$tempFile = $null
$targetPaths = @()
if ($FilePath) {
  $targetPaths = @($FilePath | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
  foreach ($p in $targetPaths) { if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { throw "file not found: $p" } }
} elseif ($Roots) {
  $Roots = @($Roots | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
  $list = foreach ($r in $Roots) { Get-ChildItem -LiteralPath $r -Recurse -File -ErrorAction SilentlyContinue | Where-Object Length -gt 512MB }
  $pick = @($list | Sort-Object Length -Descending | Select-Object -First $Files)
  if (-not $pick) { 'no large files found under specified -Roots'; exit 1 }
  $targetPaths = @($pick.FullName)
} else {
  if ($TempSizeMB -lt 16) { throw '-TempSizeMB must be >= 16' }
  $tempFile = Join-Path $env:TEMP ("nvme-readtest-temp-$PID.bin")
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

try {
  $code = {
    param($Path, $CapMB)
    $fs = [IO.FileStream]::new($Path, 'Open', 'Read', 'ReadWrite', 4096, [IO.FileOptions]0x20000000)
    try {
      $buf = [byte[]]::new(1MB); $total = 0L; $cap = $CapMB * 1MB
      while ($total -lt $cap) { $n = $fs.Read($buf, 0, $buf.Length); if ($n -le 0) { break }; $total += $n }
      $total
    } finally {
      $fs.Dispose()
    }
  }
  $sw = [Diagnostics.Stopwatch]::StartNew()
  $jobs = foreach ($p in $targetPaths) { Start-ThreadJob -ScriptBlock $code -ArgumentList $p, $CapMB }
  $bytes = ($jobs | Wait-Job | Receive-Job | Measure-Object -Sum).Sum
  $sw.Stop()
  $sec = $sw.Elapsed.TotalSeconds
  $rate = if ($sec -gt 0) { '{0:N0} MB/s' -f ($bytes / 1MB / $sec) } else { 'n/a' }
  '{0} files, {1:N0} MB in {2:N2} s = {3}' -f $targetPaths.Count, ($bytes / 1MB), $sec, $rate
} finally {
  if ($tempFile -and (Test-Path -LiteralPath $tempFile)) {
    Remove-Item -LiteralPath $tempFile -Force -ErrorAction SilentlyContinue
  }
}
