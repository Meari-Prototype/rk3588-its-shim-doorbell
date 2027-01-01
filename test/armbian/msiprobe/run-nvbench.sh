#!/bin/sh
# run-nvbench.sh <tag>：只读 NVMe 基准测试组，外加中断与 CPU 统计。
# 正常启动（MSI-X）跑一次，pci=nomsi（INTx）跑一次，比较两份日志。
# 可选环境变量：
#   MSIPROBE_DIR       nvbench 所在目录（默认本脚本目录；兼容旧名 MSI_PROBE_DIR）
#   MSIPROBE_NVME_DEV  被测块设备（默认 /dev/nvme0n1；Radxa ROCK 5T 默认值）
set -u
TAG=${1:?usage: run-nvbench.sh <tag>}
B=${MSIPROBE_DIR:-${MSI_PROBE_DIR:-$(cd "$(dirname "$0")" && pwd)}}/nvbench
D=${MSIPROBE_NVME_DEV:-/dev/nvme0n1}
if [ ! -b "$D" ]; then echo "ERROR: block device not found: $D (set MSIPROBE_NVME_DEV)" >&2; exit 2; fi
NCPUS=$(nproc)
TMPD=$(mktemp -d)
trap 'rm -rf "$TMPD"' EXIT
echo "== $TAG  $(date -Is)"; cat /proc/cmdline
echo "== nvme irqs"; grep -E 'nvme|CPU0' /proc/interrupts | cut -c1-200
echo "== irqbalance: $(systemctl is-active irqbalance 2>/dev/null || true)"
cpu_busy() { awk '/^cpu[0-9]/ {b=$2+$3+$4+$7+$8; t=b+$5+$6; printf "%s %d %d\n",$1,b,t}' /proc/stat; }
irqsum() { grep -E 'nvme' /proc/interrupts | awk -v n="$NCPUS" '{for(i=2;i<=n+1 && i<=NF;i++) if($i ~ /^[0-9]+$/) c[i]+=$i} END {for(i=2;i<=n+1;i++) printf "%d ", c[i]+0; print ""}'; }
for t in "rand 4096 1 200" "rand 4096 8 200" "rand 4096 32 200" "rand 4096 1 1" "rand 4096 32 1" "seq 1048576 4 200"; do
  set -- $t
  i0=$(irqsum); cpu_busy > "$TMPD/c0"
  "$B" "$D" "$1" "$2" "$3" 10 "$4"
  i1=$(irqsum); cpu_busy > "$TMPD/c1"
  echo "   nvme irq per CPU: $(echo "$i0" "$i1" | awk -v n="$NCPUS" '{for(i=1;i<=n;i++) printf "%d ", $(i+n)-$i}')"
  echo "   busy% per CPU:    $(paste "$TMPD/c0" "$TMPD/c1" | awk '{printf "%.0f ", 100*($5-$2)/(($6-$3)>0?($6-$3):1)}')"
done
echo "== dmesg nvme/irq warnings"; dmesg | grep -i -E 'nvme.*(timeout|abort|reset)|nobody cared|spurious|irq.*disabled' | tail -5 || true
