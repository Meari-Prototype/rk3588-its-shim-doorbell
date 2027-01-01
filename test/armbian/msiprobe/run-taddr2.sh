#!/bin/bash
# run-taddr2.sh：改 PHP_GRF_ITS_TADDR0 的因果实验（补充对照版）。每个负窗口前后夹一个正对照（P），
# 最后在 TADDR0=GICA 页时验证 CPU 写 GICA 不受影响。必须脱离 ssh 运行，日志路径由调用方指定：
#   setsid nohup bash <板上目录>/run-taddr2.sh > <log-file> 2>&1 < /dev/null &
# 默认硬件参数来自 Radxa ROCK 5T，可通过以下环境变量覆盖：
#   MSIPROBE_BDF / MSIPROBE_IF / MSIPROBE_IRQ_PAT  被测无线网卡（见 lab-common.sh）
#   MSIPROBE_NIC_BAR                               承载 ssh 的 RTL8125 MMIO BAR（默认 0xF4200000）
#   MSIPROBE_NIC_IF                                承载 ssh 的有线网口名（默认 enP4p65s0）
set -u
. "$(dirname "$0")/lab-common.sh"
TADDR=0xFD5B0028; DEF=0x0fe65; I0=0xFE640030
NICBAR=${MSIPROBE_NIC_BAR:-0xF4200000}
NIC_IF=${MSIPROBE_NIC_IF:-enP4p65s0}
kick() { local m=$(r32 $((NICBAR + 0x38))); $P w32 $((NICBAR + 0x38)) 0 >/dev/null; $P w32 $((NICBAR + 0x38)) 0x$m >/dev/null; echo "  kick NIC IntrMask=$m IntrStatus=$(r32 $((NICBAR + 0x3C)))"; }
finish() {
  $P w32 $TADDR $DEF >/dev/null; restore >/dev/null; kick
  echo "== finish: TADDR0=$(r32 $TADDR) MSI=$(setpci -s $D 0x58.l):$(setpci -s $D 0x54.l)/$(setpci -s $D 0x5c.w)"
  ip link set "$IF" down; rfkill block wifi; nmcli device set "$IF" managed yes
  GW=$(ip route | awk '/default/ {print $3; exit}')
  if [ -z "$GW" ]; then
    echo "  WARNING: no default gateway found; skipping gateway ping and interface bounce"
  elif ping -c 2 -W 2 "$GW" >/dev/null 2>&1; then
    echo "  gateway $GW reachable"
  else
    echo "  gateway $GW NOT reachable, bouncing $NIC_IF"
    ip link set "$NIC_IF" down; sleep 2; ip link set "$NIC_IF" up; sleep 8
    ping -c 2 -W 2 "$GW" >/dev/null 2>&1 && echo "  gateway reachable after bounce" || echo "  still not reachable"
  fi
  newlog; echo "== DONE"
}
trap finish EXIT
nmcli device set "$IF" managed no; rfkill unblock wifi; sleep 1; ip link set "$IF" up; sleep 3
echo "ORIG addr=$O_HI:$O_LO data=$O_DATA TADDR0=$(r32 $TADDR) NIC_IF=$NIC_IF NICBAR=$NICBAR"; trigger; sleep 4

window() {   # window <name> <taddr> <msi_lo> <data> <track_ev>
  echo "== $1: TADDR0=$2 MSI=$3 data=$4"
  $P opr 0 0 0x2100 $5 >/dev/null
  setmsi $3 00000000 $4 >/dev/null
  local c0=$(cnt)
  $P w32 $TADDR $2 >/dev/null
  iw dev "$IF" scan trigger >/dev/null 2>&1; local se=$?
  sleep 1
  $P w32 $TADDR $DEF >/dev/null
  local c1=$(cnt) t=$(opsr $I0)
  restore >/dev/null
  sleep 2
  local c2=$(cnt)
  echo "  scan-trigger exit $se; $IRQ_PAT in window $c0 -> $c1 (+$((c1 - c0))); after restore -> $c2 (+$((c2 - c1)), scan alive check)"
  echo "  Track ITS0 (0x2100,$5): $t; TADDR0 back to $(r32 $TADDR)"
  kick
  sleep 4
}

window P1          0x0fe61 fe610040 0000 0
window N-off44     0x0fe61 fe610044 0000 0
window P2          0x0fe61 fe610040 0000 0
window N-off00     0x0fe61 fe610000 0000 0
window P3          0x0fe61 fe610040 0000 0
window N-off8040   0x0fe61 fe618040 0000 0
window P4          0x0fe61 fe610040 0000 0
window N-orig      0x0fe61 fe650040 0000 0
window P5          0x0fe61 fe610040 0000 0

echo "== C: CPU SETSPI to GICA while TADDR0=0x0fe61"
$P w32 $TADDR 0x0fe61 >/dev/null; $P w32 0xFE610040 0x1c8 >/dev/null; S1=$(r32 0xFE600238); $P w32 0xFE610048 0x1c8 >/dev/null; S2=$(r32 0xFE600238); $P w32 $TADDR $DEF >/dev/null
echo "  ISPENDR14 after SETSPI=$S1 after CLRSPI=$S2 (bit8 = INTID 456); TADDR0 back to $(r32 $TADDR)"; kick
