#!/bin/sh
# wd-test.sh：在常规模式（非诊断模式）下测试垫片的 ITS 看门狗（脱离终端、以 root 运行，垫片在运行且
# ItsShimMode 为 0x01）：用 stallits.ko（一条未定义命令）让 ITS0 停住，然后不断在核之间挪动 ITS0 的 MSI，
# 让 Linux 发 ITS 命令并轮询 GITS_CREADR（每条命令等 1 秒后报 "ITS queue timeout"）。预期：GITS_CREADR
# 10 秒没有前进后垫片 panic（原因 11），开发板复位，下一次启动跳过垫片。
# ITS0 管 PCIe 段 2-4，其中包括正在用的以太网口：停住后网络中断。日志：$OUT。不启用 set -e（insmod 故意返回 -ECANCELED）。
set -u
D=${MSIPROBE_DIR:-${MSI_PROBE_DIR:-$(cd "$(dirname "$0")" && pwd)}}   # shimstat.py 与 stallits/ 所在的板上目录
PCI_GLOB=${WD_TEST_PCI_GLOB:-'000[234]:*'}
OUT=$D/wd-test.txt
exec > "$OUT" 2>&1
date; cat /proc/uptime
IRQS=$(for d in /sys/bus/pci/devices/$PCI_GLOB; do [ -d "$d/msi_irqs" ] && ls "$d/msi_irqs" 2>/dev/null; done | tr '\n' ' ')
echo "ITS0 irqs: $IRQS"
python3 -I $D/shimstat.py | head -1
sync
insmod $D/stallits/stallits.ko
dmesg | grep stallits | tail -2
sync
for r in $(seq 1 40); do
  for i in $IRQS; do
    printf "%x" $((1 << (r % 8))) > /proc/irq/$i/smp_affinity 2>/dev/null
  done
  echo "round $r uptime $(cut -d' ' -f1 /proc/uptime) $(dmesg | grep -c -i 'ITS queue timeout') ITS queue timeouts"
  sync
done
echo "survived 40 rounds"; sync
