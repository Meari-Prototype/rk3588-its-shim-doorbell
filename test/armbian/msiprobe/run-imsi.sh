#!/bin/bash
# run-imsi.sh：段 2 控制器（pcie@fe170000）DWC 内置 MSI 接收器（iMSI-RX）的截获实验。不改 TADDR，不影响 ssh。
# 默认硬件参数来自 Radxa ROCK 5T，可通过环境变量覆盖：
#   MSIPROBE_BDF / MSIPROBE_IF / MSIPROBE_IRQ_PAT  见 lab-common.sh
#   MSIPROBE_SEG2_DBI                              段 2 控制器 DBI 基址（默认 0xA40800000）
#   MSIPROBE_SEG2_APB                              段 2 控制器 APB/CLIENT 基址（默认 0xFE170000）
set -u
. "$(dirname "$0")/lab-common.sh"
DBI=${MSIPROBE_SEG2_DBI:-0xA40800000}
APB=${MSIPROBE_SEG2_APB:-0xFE170000}
TMPD=$(mktemp -d)
CMA_OUT=$TMPD/msiprobe-cma.out
d() { printf %#x $(( DBI + $1 )); }
show() {
  local s=""
  for g in 0 1 2 3 4 5 6 7; do local v=$(r32 $(d $(( 0x830 + 12 * g )))); [ "$v" != "00000000" ] && s="$s g$g=$v"; done
  echo "  iMSI status:${s:- none}"
}
clr() { for g in 0 1 2 3 4 5 6 7; do $P w32 $(d $(( 0x830 + 12 * g ))) 0xffffffff >/dev/null; done; }
setall() { for g in 0 1 2 3 4 5 6 7; do $P w32 $(d $(( 0x828 + 12 * g ))) $1 >/dev/null; $P w32 $(d $(( 0x82C + 12 * g ))) $2 >/dev/null; done; }
client() { echo "  CLIENT MSG_RX=$(r32 $(( APB + 0x4 ))) LEGACY=$(r32 $(( APB + 0x8 ))) ERR=$(r32 $(( APB + 0xC ))) MISC=$(r32 $(( APB + 0x10 ))) PMC=$(r32 $(( APB + 0x14 )))"; }
gicp() { echo "  GICD ISPENDR8=$(r32 0xFE600220) ISENABLER8=$(r32 0xFE600120)"; }
cleanup() {
  setall 0 0; clr; $P w32 $(d 0x820) 0 >/dev/null; $P w32 $(d 0x824) 0 >/dev/null
  $P w32 0xFE600120 0x00090000 >/dev/null; restore
  rm -rf "$TMPD"
}
trap cleanup EXIT
echo "ORIG addr=$O_HI:$O_LO data=$O_DATA"; trigger
echo "== C0 baseline"; show; client; gicp

echo "== C1 capture: MSI_CTRL_ADDR=0xFE610040, all vectors enabled+masked, device data 0x0005"
$P w32 $(d 0x820) 0xFE610040 >/dev/null; $P w32 $(d 0x824) 0 >/dev/null; setall 0xffffffff 0xffffffff
echo "  ADDR=$(r32 $(d 0x824)):$(r32 $(d 0x820)) g0 EN=$(r32 $(d 0x828)) MASK=$(r32 $(d 0x82C))"
setmsi fe610040 00000000 0005; trigger; show; client; gicp

echo "== C2 data mapping"
for v in 0025 01c8 00ff 0100; do clr; setmsi fe610040 00000000 $v; trigger; echo "  data $v:"; show; done

echo "== C4 summary interrupt routing (status from data 0x0100 still set, masked)"
gicp; client
$P w32 0xFE6001A0 0x00090000 >/dev/null; echo "  272/275 disabled at GICD:"; gicp
setall 0xffffffff 0; echo "  unmasked:"; gicp; client
setall 0xffffffff 0xffffffff; echo "  masked again:"; gicp; client
clr; show; gicp
$P w32 0xFE600120 0x00090000 >/dev/null; echo "  272/275 re-enabled:"; gicp

echo "== C3 termination: MSI_CTRL_ADDR = CMA buffer"
$P cma 16 20 > "$CMA_OUT" 2>&1 &
DP=$!
for i in $(seq 1 100); do grep -q -E '^(PHYS|cannot|DMA|open|cma)' "$CMA_OUT" && break; sleep 0.1; done
PA=$(awk '/^PHYS/ {print $2}' "$CMA_OUT")
if [ -z "$PA" ]; then echo "  ABORT: no buffer"; wait "$DP" 2>/dev/null || true; exit 3; fi
T=$(( PA + 0x100000 + 0x100 ))
if [ "$T" -lt $(( 0xCBE00000 )) ] || [ "$T" -ge $(( 0xDBE00000 )) ]; then echo "  ABORT: target outside CMA"; wait "$DP" 2>/dev/null || true; exit 3; fi
clr; $P w32 $(d 0x820) $(printf %#x $T) >/dev/null; echo "  ADDR=$(r32 $(d 0x820))"
setmsi $(printf %08x $T) 00000000 0007; trigger; show; restore
wait "$DP"; grep -E '^(CHANGED|RESULT)' "$CMA_OUT" | sed 's/^/  /'

echo "== cleanup"; cleanup; trap - EXIT; show; echo "  ADDR=$(r32 $(d 0x824)):$(r32 $(d 0x820)) g0 EN=$(r32 $(d 0x828)) MASK=$(r32 $(d 0x82C))"; gicp
echo "== restored:"; trigger
newlog
