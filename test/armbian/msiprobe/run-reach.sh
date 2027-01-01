#!/bin/bash
# run-reach.sh：可达性扫描。让无线网卡把 MSI（数据 0x5a5a，设备发出的是 32 位写 0x00005a5a）写到各类目标，
# 用 CPU 读回看有没有落地，然后由 CPU 恢复原值。目标都选"写了无副作用、能读回"的寄存器或存储。不改 TADDR。
# 默认硬件参数来自 Radxa ROCK 5T，可通过 MSIPROBE_BDF/IF/IRQ_PAT 覆盖（见 lab-common.sh）。
set -u
. "$(dirname "$0")/lab-common.sh"
TMPD=$(mktemp -d)
CMA_OUT=$TMPD/msiprobe-cma.out
trap 'restore; rm -rf "$TMPD"' EXIT
echo "ORIG addr=$O_HI:$O_LO data=$O_DATA"; trigger

echo "== R0 positive control: DRAM below 4GB (CMA)"
$P cma 16 20 > "$CMA_OUT" 2>&1 &
DP=$!
for i in $(seq 1 100); do grep -q -E '^(PHYS|cannot|DMA|open|cma)' "$CMA_OUT" && break; sleep 0.1; done
PA=$(awk '/^PHYS/ {print $2}' "$CMA_OUT")
if [ -z "$PA" ]; then echo "  ABORT: no buffer ($(tr '\n' ' ' < "$CMA_OUT"))"; wait "$DP" 2>/dev/null || true; exit 3; fi
T=$(( PA + 0x100000 + 0x100 ))
if [ "$T" -lt $(( 0xCBE00000 )) ] || [ "$T" -ge $(( 0xDBE00000 )) ]; then echo "  ABORT: target outside CMA"; wait "$DP" 2>/dev/null || true; exit 3; fi
setmsi $(printf %08x $T) 00000000 5a5a; trigger; restore
wait "$DP"; grep -E '^(CHANGED|RESULT)' "$CMA_OUT" | sed 's/^/  /'

probe() {   # probe <name> <addr>
  local b=$(r32 $2)
  setmsi $(printf %08x $(( $2 & 0xffffffff ))) $(printf %08x $(( $2 >> 32 ))) 5a5a; trigger; restore
  local a=$(r32 $2)
  $P w32 $2 0x$b >/dev/null
  printf "  %-34s %#x  before=%s after=%s restored=%s  %s\n" "$1" $2 $b $a $(r32 $2) "$([ "$a" != "$b" ] && echo LANDED || echo no-change)"
}
echo "== R1 targets"
probe "GICD_IPRIORITYR(456-459)"   0xFE6005C8
probe "GICR(CPU0)_IPRIORITYR4"     0xFE690410
probe "UART2 SCR (pd_bus periph)"  0xFEB5001C
probe "SYSTEM_SRAM (rkvdec area)"  0xFF0EF040
probe "seg3 DBI iMSI ADDR_LO"      0xA40C00820
probe "seg2 DBI iMSI ADDR_LO(self)" 0xA40800820

echo "== R2 ITS0 control frame (GITS_OPR low half)"
$P opr 0 4 0 0 >/dev/null; b=$($P r64 0xFE640028 | awk '{print $3}')
setmsi fe640028 00000000 5a5a; trigger; restore
a=$($P r64 0xFE640028 | awk '{print $3}'); $P opr 0 4 0 0 >/dev/null
echo "  GITS_OPR before=$b after=$a $([ "$a" != "$b" ] && echo LANDED || echo no-change)"
trap - EXIT
rm -rf "$TMPD"
newlog
