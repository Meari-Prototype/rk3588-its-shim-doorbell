#!/bin/bash
# run-msi-t6.sh：设备 -> 4GB 以下的 DRAM（CMA 区里分出的一块，物理地址由 CMA 位图前后之差算出）。
# 默认硬件参数来自 Radxa ROCK 5T，可通过 MSIPROBE_BDF/IF/IRQ_PAT 覆盖（见 lab-common.sh）。
# 通过 lab-common.sh 获取实验锁、校验原值并在 EXIT 时恢复 MSI。
set -u
. "$(dirname "$0")/lab-common.sh"
TMPD=$(mktemp -d)
CMA_OUT=$TMPD/msiprobe-cma.out
trap 'restore; rm -rf "$TMPD"' EXIT

echo "ORIG addr=$O_HI:$O_LO data=$O_DATA ctl=$O_CTL"; trigger
echo "== T6 device -> DRAM below 4GB (CMA)"
$P cma 16 30 > "$CMA_OUT" 2>&1 &
DP=$!
for i in $(seq 1 100); do grep -q -E '^(PHYS|cannot|DMA|open|cma)' "$CMA_OUT" && break; sleep 0.1; done
PA=$(awk '/^PHYS/ {print $2}' "$CMA_OUT")
if [ -z "$PA" ]; then echo "  ABORT: no buffer address ($(tr '\n' ' ' < "$CMA_OUT"))"; wait "$DP" 2>/dev/null || true; exit 3; fi
T=$(( PA + 0x100000 + 0x100 ))
if [ $(( T >> 32 )) -ne 0 ] || [ "$T" -lt $(( 0xCBE00000 )) ] || [ "$T" -ge $(( 0xDBE00000 )) ]; then
  echo "  ABORT: target $(printf %#x "$T") is outside the CMA area"
  wait "$DP" 2>/dev/null || true
  exit 3
fi
echo "  buffer $PA, target $(printf %#x "$T")"
setmsi "$(printf %08x "$T")" 00000000 beef
trigger; restore
wait "$DP"; sed 's/^/  /' "$CMA_OUT" | head -8
echo "  after restore:"; trigger
trap - EXIT
rm -rf "$TMPD"
newlog
