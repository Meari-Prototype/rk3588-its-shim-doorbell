#!/bin/sh
# shim-tests.sh：Armbian 下对垫片的板上检查（以 root 运行，垫片在运行）：
# 状态与日志、垫片内存和固件卷的写保护、经 HVC 与 SMC 的厂商调用、对错误入口的 CPU_ON 拒绝，以及 CPU 热插拔
# 循环。结果输出到 stdout；不改任何 UEFI 变量。不启用 set -e（shimhvc.ko 的 insmod 故意返回 -ECANCELED）。
# 默认不清空整机 dmesg（改为按行号读取新增日志）；如确需清空可设 SHIM_TESTS_CLEAR_DMESG=1。
# 用法：sh shim-tests.sh [热插拔轮数，默认 30]
set -u
D=${MSIPROBE_DIR:-${MSI_PROBE_DIR:-$(cd "$(dirname "$0")" && pwd)}}   # shimstat.py、fvcheck.py、rotest.py、shimhvc/ 所在目录
R=${1:-30}
case "$R" in
  ''|*[!0-9]*|0) echo "ERROR: rounds must be a positive integer (got '$R')" >&2; exit 2 ;;
esac
restore_cpus() {
  for c in 1 2 3 4 5 6 7; do
    if [ -w "/sys/devices/system/cpu/cpu$c/online" ]; then
      echo 1 > "/sys/devices/system/cpu/cpu$c/online" 2>/dev/null || true
    fi
  done
}
trap restore_cpus EXIT

echo "== state"; python3 -I "$D/shimstat.py" | head -24
echo "== fv descriptors"; python3 -I "$D/fvcheck.py"
echo "== write protection (same value written back)"; python3 -I "$D/rotest.py" 0x080000B0 0x00300000 0x006FF000
echo "== vendor calls, PSCI failure paths"
if [ "${SHIM_TESTS_CLEAR_DMESG:-0}" = "1" ]; then
  dmesg -C
  K0=0
else
  K0=$(dmesg | wc -l)
fi
insmod "$D/shimhvc/shimhvc.ko" smc=1 psci=1 2>/dev/null
echo 0 > /sys/devices/system/cpu/cpu7/online; sleep 1
insmod "$D/shimhvc/shimhvc.ko" badentry=0x700 2>/dev/null
echo 1 > /sys/devices/system/cpu/cpu7/online
dmesg | tail -n +$((K0 + 1)) | grep shimhvc || true
echo "cpus online: $(cat /sys/devices/system/cpu/online)"
echo "== hotplug: $R rounds, cpu1-7"
n=0
for r in $(seq 1 "$R"); do
  for c in 1 2 3 4 5 6 7; do echo 0 > "/sys/devices/system/cpu/cpu$c/online"; done
  for c in 1 2 3 4 5 6 7; do echo 1 > "/sys/devices/system/cpu/cpu$c/online" && n=$((n + 1)); done
done
echo "onlined $n times; cpus online: $(cat /sys/devices/system/cpu/online)"
echo "== state after"; python3 -I "$D/shimstat.py" --all | sed -n '1,/^log:/p'
python3 -I "$D/shimstat.py" --all | grep -E "PROTECT|REFUSED|INJECT|CATCHUP|ITS_VALID|PANIC|STALL|STUCK" | head -20
