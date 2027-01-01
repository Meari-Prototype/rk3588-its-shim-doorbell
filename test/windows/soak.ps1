# soak.ps1：rk3588-its-shim-doorbell。持续 $Minutes 分钟的只读磁盘负载：一轮轮随机 4 KiB 读（任意核上 16 线程，
# 核 4-7 上 32 线程）和顺序 1 MiB 读，带时间戳记录到脚本旁的 soak.log。作为计划任务运行。
param([int]$Minutes = 60)
$log = Join-Path $PSScriptRoot 'soak.log'
"start $(Get-Date -Format s) boot $((Get-CimInstance Win32_OperatingSystem).LastBootUpTime.ToString('s')) minutes $Minutes" | Set-Content $log
$end = (Get-Date).AddMinutes($Minutes); $round = 0
while ((Get-Date) -lt $end) {
  $round++
  $a = pwsh -NoProfile -File (Join-Path $PSScriptRoot 'nvme-iops.ps1') -Threads 16 -Seconds 50
  $b = pwsh -NoProfile -File (Join-Path $PSScriptRoot 'nvme-iops.ps1') -Threads 32 -Seconds 50 -Affinity 0xF0
  $c = pwsh -NoProfile -File (Join-Path $PSScriptRoot 'nvme-readtest.ps1')
  "$(Get-Date -Format s) round $round | $a | $b | $c" | Add-Content $log
}
"done $(Get-Date -Format s) rounds $round" | Add-Content $log
