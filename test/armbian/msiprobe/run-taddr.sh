#!/bin/bash
# run-taddr.sh：改 PHP_GRF_ITS_TADDR0 的因果实验。必须脱离 ssh 运行，日志路径由调用方指定：
#   setsid nohup bash <板上目录>/run-taddr.sh > <log-file> 2>&1 < /dev/null &
# 每个窗口约 1 秒：改 TADDR0 → 触发无线网卡扫描 → 1 秒后恢复 TADDR0 与 MSI。窗口里 ITS0 下的其它设备（含承载 ssh 的
# 有线网卡）发往 0xFE650040 的 MSI 会被丢弃，因此每个窗口后重写一次网卡 IntrMask（先 0 再原值）使其重发。
# 不碰 TADDR1（ITS1 下是 NVMe 系统盘）。
# 默认硬件参数来自 Radxa ROCK 5T，可通过以下环境变量覆盖：
#   MSIPROBE_BDF / MSIPROBE_IF / MSIPROBE_IRQ_PAT  被测无线网卡（见 lab-common.sh）
#   MSIPROBE_NIC_BAR                               承载 ssh 的 RTL8125 MMIO BAR（默认 0xF4200000）
#   MSIPROBE_NIC_IF                                承载 ssh 的有线网口名（默认 enP4p65s0）
set -u
. "$(dirname "$0")/lab-common.sh"
TADDR=0xFD5B0028; DEF=0x0fe65; I0=0xFE640030
NICBAR=${MSIPROBE_NIC_BAR:-0xF4200000}
NIC_IF=${MSIPROBE_NIC_IF:-enP4p65s0}
TMPD=$(mktemp -d)
CMA_OUT=$TMPD/msiprobe-cma.out
kick() { local m=$(r32 $((NICBAR + 0x38))); $P w32 $((NICBAR + 0x38)) 0 >/dev/null; $P w32 $((NICBAR + 0x38)) 0x$m >/dev/null; echo "  kick NIC IntrMask=$m IntrStatus=$(r32 $((NICBAR + 0x3C)))"; }
finish() {
  $P w32 $TADDR $DEF >/dev/null; restore >/dev/null; kick
  rm -rf "$TMPD"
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

window W0-control  $DEF   fe610040 0000 0
window W1-gica     0x0fe61 fe610040 0000 0
window W2-orig     0x0fe61 fe650040 0000 0
window W4a-off44   0x0fe61 fe610044 0000 0
window W4b-off00   0x0fe61 fe610000 0000 0
window W4c-off8040 0x0fe61 fe618040 0000 0

cma_window() {   # cma_window <name> <use_taddr 0|1>
  $P cma 16 14 > "$CMA_OUT" 2>&1 &
  local dp=$!
  for i in $(seq 1 100); do grep -q -E '^(PHYS|cannot|DMA|open|cma)' "$CMA_OUT" && break; sleep 0.1; done
  local pa=$(awk '/^PHYS/ {print $2}' "$CMA_OUT")
  if [ -z "$pa" ]; then echo "== $1 ABORT: no buffer"; wait "$dp" 2>/dev/null || true; return; fi
  local page=$(( pa + 0x100000 ))
  if [ "$page" -lt $(( 0xCBE00000 )) ] || [ $(( page + 0x10000 )) -gt $(( 0xDBE00000 )) ]; then
    echo "== $1 ABORT: page outside CMA"; wait "$dp" 2>/dev/null || true; return
  fi
  local tv=$DEF; [ "$2" = 1 ] && tv=$(printf %#x $(( page >> 16 )))
  window "$1(page $(printf %#x $page))" $tv $(printf %08x $(( page + 0x40 ))) 0000 0
  wait "$dp"; grep -E '^(CHANGED|RESULT)' "$CMA_OUT" | sed 's/^/  /'
}
cma_window W5b-dram-no-taddr 0
cma_window W5-dram-taddr     1
