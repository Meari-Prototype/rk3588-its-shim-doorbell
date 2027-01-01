#!/bin/sh
# run-devid.sh：段 2 控制器的总线号挪动后，验证它发给 ITS0 的 DeviceID。
# 前提：已应用 overlay test/armbian/overlay/msi-seg2-bus50.dts（bus-range 0x50-0x5f，
# msi-map 0x5000 -> its0 0x5000），这样 Radxa ROCK 5T 上的无线网卡枚举为 0002:51:00.0。
#   原始 RID          -> Track (0x5100,0) 完成，中断持续到达
#   带段号前缀        -> Track (0x2100,0) 完成，没有中断
# 可选环境变量：
#   MSIPROBE_DIR        msiprobe 所在目录（默认本脚本目录；兼容旧名 MSI_PROBE_DIR）
#   MSIPROBE_DEVID_BDF  挪动总线后的设备 BDF（默认 0002:51:00.0）
#   MSIPROBE_IF         无线网卡接口名（未设时自动匹配 wl*）
#   MSIPROBE_IRQ_PAT    /proc/interrupts 中匹配关键词（默认 rtw89）
set -u
P=${MSIPROBE_DIR:-${MSI_PROBE_DIR:-$(cd "$(dirname "$0")" && pwd)}}/msiprobe
BDF=${MSIPROBE_DEVID_BDF:-0002:51:00.0}
IRQ_PAT=${MSIPROBE_IRQ_PAT:-rtw89}
IF=${MSIPROBE_IF:-$(ip -br link | grep -o '^wl[^ ]*' | head -1)}
if [ -z "$IF" ]; then echo "ABORT: no wireless interface found (set MSIPROBE_IF)" >&2; exit 2; fi
echo "BDF=$BDF IF=$IF IRQ_PAT=$IRQ_PAT"
cnt() { grep "$IRQ_PAT" /proc/interrupts | awk -v n="$(nproc)" '{for(i=2;i<=n+1 && i<=NF;i++) if($i ~ /^[0-9]+$/) s+=$i} END {print s+0}'; }
echo "MSI cap: $(setpci -s "$BDF" 0x54.l 0x58.l 0x5c.w | tr '\n' ' ')"
nmcli device set "$IF" managed no; rfkill unblock wifi; sleep 1; ip link set "$IF" up; sleep 3
echo "== Trial ITS0 (0x5100,0)"; "$P" opr 0 1 0x5100 0 | tail -1
echo "== Trial ITS0 (0x2100,0)"; "$P" opr 0 1 0x2100 0 | tail -1
for D in 0x5100 0x2100; do
  echo "== Track ITS0 ($D, 0), then scan"; "$P" opr 0 0 "$D" 0 >/dev/null
  c0=$(cnt); timeout 15 iw dev "$IF" scan >/dev/null 2>&1; echo "  scan exit $?; $IRQ_PAT count $c0 -> $(cnt)"
  "$P" r64 0xFE640030
done
"$P" opr 0 4 0 0 >/dev/null   # 中止 Track
ip link set "$IF" down; rfkill block wifi; nmcli device set "$IF" managed yes
