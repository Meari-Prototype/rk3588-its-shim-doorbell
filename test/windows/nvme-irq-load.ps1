#Requires -Version 7.0
# nvme-irq-load.ps1：对指定文件或目录做约 8 秒的无缓冲顺序读，同时采样每个 CPU 的中断/秒与 DPC 排队/秒
# （Win32_PerfFormattedData_Counters_ProcessorInformation，不受 Windows 显示语言影响）。
# 默认不扫描个人目录：未指定 -FilePath 或 -Root 时在 %TEMP% 创建临时测试文件（默认 256 MiB）并在结束时清理。
param(
  [string]$FilePath = '',
  [string]$Root = '',
  [int]$TempSizeMB = 256
)
$ErrorActionPreference = 'Stop'

$tempFile = $null
if ($FilePath) {
  if (-not (Test-Path -LiteralPath $FilePath -PathType Leaf)) { throw "file not found: $FilePath" }
  $target = (Resolve-Path -LiteralPath $FilePath).Path
} elseif ($Root) {
  $f = Get-ChildItem -LiteralPath $Root -Recurse -File -ErrorAction SilentlyContinue | Sort-Object Length -Descending | Select-Object -First 1
  if (-not $f) { throw "no readable file found under $Root" }
  $target = $f.FullName
} else {
  if ($TempSizeMB -lt 16) { throw '-TempSizeMB must be >= 16' }
  $tempFile = Join-Path $env:TEMP ("nvme-irq-load-temp-$PID.bin")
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
  $target = $tempFile
}

try {
  $lenGB = [math]::Round((Get-Item -LiteralPath $target).Length / 1GB, 2)
  "target size: $lenGB GB$(if ($tempFile) { ' (temporary file)' })"
  $job = Start-ThreadJob -ArgumentList $target -ScriptBlock {
    param($p)
    $fs = [System.IO.FileStream]::new($p, 'Open', 'Read', 'Read', 1MB, [System.IO.FileOptions]0x20000000)  # FILE_FLAG_NO_BUFFERING
    try {
      $buf = [byte[]]::new(1MB); $sw = [Diagnostics.Stopwatch]::StartNew(); $tot = 0L
      while ($sw.Elapsed.TotalSeconds -lt 8) { $n = $fs.Read($buf, 0, $buf.Length); if ($n -le 0) { $fs.Position = 0 } else { $tot += $n } }
      '{0:N0} MiB/s' -f ($tot / 1MB / $sw.Elapsed.TotalSeconds)
    } finally {
      $fs.Dispose()
    }
  }
  Start-Sleep 1
  # 预热一次格式化计数器后采样 5 次
  $null = Get-CimInstance Win32_PerfFormattedData_Counters_ProcessorInformation | Where-Object Name -notmatch '_Total'
  $rows = 1..5 | ForEach-Object {
    Start-Sleep 1
    Get-CimInstance Win32_PerfFormattedData_Counters_ProcessorInformation | Where-Object Name -notmatch '_Total'
  }
  "cpu   irq/s  dpc/s"
  $rows | Group-Object Name | Sort-Object Name | ForEach-Object {
    '{0,-5} {1,6:N0} {2,6:N0}' -f $_.Name,
      ($_.Group | Measure-Object InterruptsPersec -Average).Average,
      ($_.Group | Measure-Object DPCsQueuedPersec -Average).Average
  }
  "read: $(Receive-Job $job -Wait -AutoRemoveJob)"
} finally {
  if ($tempFile -and (Test-Path -LiteralPath $tempFile)) {
    Remove-Item -LiteralPath $tempFile -Force -ErrorAction SilentlyContinue
  }
}
