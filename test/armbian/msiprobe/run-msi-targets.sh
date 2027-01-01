#!/bin/bash
# run-msi-targets.sh：把被测无线网卡（默认 Radxa ROCK 5T 段 2 的 0002:21:00.0，可通过 MSIPROBE_BDF/IF/IRQ_PAT 覆盖）
# 的 MSI 地址/数据临时改到各个目标，用 iw scan 触发中断，观察写入是否落到目标：
#   DRAM：msiprobe dram 盯住的那一页里出现 0x0000beef；
#   GIC：GICD_ISPENDR14 的 bit8（INTID 456，电平配置、未使能，SETSPI 置上的 pending 会保留到 CLRSPI）。
# 通过 lab-common.sh 获取实验锁、校验原值并用 readback 核对的 restore()，在 EXIT 时兜底恢复。
# 前提：目标无线网卡已 up（NetworkManager 不接管、rfkill 已解除）；同目录下的 msiprobe 已编译。
set -u
. "$(dirname "$0")/lab-common.sh"
TMPD=$(mktemp -d)
DRAM_OUT=$TMPD/msiprobe-dram.out
trap 'restore; rm -rf "$TMPD"' EXIT

pend() { $P gic | awk '/^ISPENDR14/ {print "ISPENDR14=" $2}'; }
echo "ORIG addr=$O_HI:$O_LO data=$O_DATA ctl=$O_CTL"

echo "== T0 baseline (ITS GITS_TRANSLATER)"; trigger

echo "== T1 CPU writes SETSPI_NSR (control for the GIC side)"
for base in 0xFE610040 0xFE600040; do
  clr=$(printf '%#x' $(( base + 8 )))
  echo " -- via $base"; pend; $P w32 $base 0x1c8; pend; $P w32 $clr 0x1c8; pend
done

echo "== T2 device -> DRAM (control for the redirect itself)"
$P dram 30 > "$DRAM_OUT" 2>&1 &
DP=$!
for i in $(seq 1 50); do grep -q '^PHYS' "$DRAM_OUT" && break; sleep 0.1; done
PA=$(awk '/^PHYS/ {print $2}' "$DRAM_OUT")
if [ -z "$PA" ]; then echo "  ABORT: no DRAM page address ($(tr '\n' ' ' < "$DRAM_OUT"))"; wait "$DP" 2>/dev/null || true; exit 3; fi
T=$(( PA + 0x100 ))
echo "  page $PA, target $(printf %#x $T)"
setmsi "$(printf %08x $(( T & 0xffffffff )))" "$(printf %08x $(( T >> 32 )))" beef
trigger
restore
wait "$DP"; sed 's/^/  /' "$DRAM_OUT" | head -12

for tgt in fe610040 fe600040; do
  echo "== device -> GIC $tgt (data 0x1c8 = INTID 456)"
  pend; setmsi "$tgt" 00000000 01c8; trigger; pend
  restore; echo "  after restore:"; trigger
  $P w32 "0x$(printf %x $(( 0x$tgt + 8 )))" 0x1c8 >/dev/null; pend
done

echo "== final"; restore; trigger
trap - EXIT
rm -rf "$TMPD"
newlog
