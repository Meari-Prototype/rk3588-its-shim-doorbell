#!/bin/bash
# movi-stress.sh：垫片下的中断迁移与多段 MSI 负载（Linux，root）：
# NVMe 盘上四个直接 I/O 读进程，经以太网口的 ping 洪泛，每 50 ms 改一次每个可迁移的 ITS-MSI
# 中断的亲和性（每次改动在 ITS 上是一条 MOVI，或一对 MAPTI/DISCARD）。
# 可选环境变量：
#   MSIPROBE_NVME_DEV   被测块设备（默认 /dev/nvme0n1；Radxa ROCK 5T 默认值）
#   MOVI_SKIP_STEP      每个读进程的跳过块数（bs=64k，默认 100000 ≈ 6.1 GiB；小盘可调小或设为 0）
#   MOVI_DMESG_IGNORE   传给 grep -v -i -E 的忽略词（默认 "EDAC|firmware"）
# 用法：movi-stress.sh <ping 目标> [轮数，默认 600]
set -u
T=${1:?usage: movi-stress.sh <ping-target> [rounds]}
R=${2:-600}
if ! [[ $R =~ ^[1-9][0-9]*$ ]]; then
  echo "ERROR: rounds must be a positive integer (got '$R')" >&2
  exit 2
fi
NVME_DEV=${MSIPROBE_NVME_DEV:-/dev/nvme0n1}
SKIP_STEP=${MOVI_SKIP_STEP:-100000}
IGNORE_PAT=${MOVI_DMESG_IGNORE:-EDAC|firmware}
if [ ! -b "$NVME_DEV" ]; then
  echo "ERROR: block device not found: $NVME_DEV (set MSIPROBE_NVME_DEV)" >&2
  exit 2
fi
NCPUS=$(nproc)
TMPD=$(mktemp -d)
trap 'rm -rf "$TMPD"' EXIT

sum_its_msi() {
  grep -E "ITS-MSI|ITS-PCI-MSI" /proc/interrupts | awk -v n="$NCPUS" '{for(i=2;i<=n+1 && i<=NF;i++) if($i ~ /^[0-9]+$/) t+=$i} END {print t+0}'
}
before=$(sum_its_msi)
for j in 1 2 3 4; do
  dd if="$NVME_DEV" of=/dev/null bs=64k count=60000 iflag=direct skip=$((j * SKIP_STEP)) 2>"$TMPD/dd$j.txt" &
done
ping -f -c 20000 -s 1000 -q "$T" > "$TMPD/ping.txt" 2>&1 &
irqs=$(grep -E "ITS-MSI|ITS-PCI-MSI" /proc/interrupts | awk -F: '{print $1}' | tr -d ' ')
moved=0; refused=0
for r in $(seq 1 "$R"); do
  for i in $irqs; do
    if printf "%x" $((1 << (RANDOM % NCPUS))) > "/proc/irq/$i/smp_affinity" 2>/dev/null; then
      moved=$((moved + 1))
    else
      refused=$((refused + 1))
    fi
  done
  sleep 0.05
done
wait
after=$(sum_its_msi)
echo "affinity changes: $moved accepted, $refused refused (managed interrupts); ITS-MSI interrupts: $((after - before))"
for j in 1 2 3 4; do tail -1 "$TMPD/dd$j.txt"; done
tail -2 "$TMPD/ping.txt"
dmesg | grep -i -E "timeout|reset|error|fail" | grep -v -i -E "$IGNORE_PAT" | tail -5 || true
