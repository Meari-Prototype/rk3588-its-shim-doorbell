#!/bin/bash
# run-msi-targets2.sh：补充测试，排除"地址宽度"与"外设空间一概不通"两种解释（前提同 run-msi-targets.sh）。
# 默认硬件参数来自 Radxa ROCK 5T，可通过以下环境变量覆盖：
#   MSIPROBE_BDF / MSIPROBE_IF / MSIPROBE_IRQ_PAT  见 lab-common.sh
#   MSIPROBE_PEER_MAR0                             对端 PCIe 设备 BAR 组播过滤寄存器物理地址（默认 0xF3200008）
# 通过 lab-common.sh 获取实验锁、校验原值并在 EXIT 时恢复 MSI。
set -u
. "$(dirname "$0")/lab-common.sh"
PEER_MAR0=${MSIPROBE_PEER_MAR0:-0xF3200008}
TMPD=$(mktemp -d)
DRAM_OUT=$TMPD/msiprobe-dram.out
trap 'restore; rm -rf "$TMPD"' EXIT

echo "ORIG addr=$O_HI:$O_LO data=$O_DATA ctl=$O_CTL"; trigger

echo "== T6 device -> DRAM below 4GB"
$P dram 30 low > "$DRAM_OUT" 2>&1 &
DP=$!
for i in $(seq 1 100); do grep -q '^PHYS' "$DRAM_OUT" && break; sleep 0.1; done
PA=$(awk '/^PHYS/ {print $2}' "$DRAM_OUT")
if [ -z "$PA" ]; then echo "  ABORT: no page address ($(tr '\n' ' ' < "$DRAM_OUT"))"; wait "$DP" 2>/dev/null || true; exit 3; fi
T=$(( PA + 0x100 ))
echo "  page $PA, target $(printf %#x $T)"
setmsi "$(printf %08x $(( T & 0xffffffff )))" "$(printf %08x $(( T >> 32 )))" beef
trigger; restore
wait "$DP"; sed 's/^/  /' "$DRAM_OUT" | head -8

echo "== T7 device -> peer device BAR (MAR0 at $PEER_MAR0)"
M0=$($P r32 "$PEER_MAR0" | awk '{print $3}')
if [ -n "$M0" ]; then
  echo "  MAR0 before: $M0"
  setmsi "$(printf %08x $(( PEER_MAR0 )))" 00000000 005a; trigger; restore
  M1=$($P r32 "$PEER_MAR0" | awk '{print $3}'); echo "  MAR0 after:  $M1"
  $P w32 "$PEER_MAR0" "0x$M0" >/dev/null; echo "  MAR0 restored: $($P r32 "$PEER_MAR0" | awk '{print $3}')"
else
  echo "  SKIP T7: cannot read $PEER_MAR0"
fi

echo "== T8 device -> GICA again, INTID 457"
$P gic | grep ISPENDR14; setmsi fe610040 00000000 01c9; trigger; $P gic | grep ISPENDR14
restore; trigger
$P w32 0xFE610048 0x1c9 >/dev/null; $P gic | grep ISPENDR14

trap - EXIT
rm -rf "$TMPD"
newlog
