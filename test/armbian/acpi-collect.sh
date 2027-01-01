#!/bin/sh
# acpi-collect.sh：部署到板上（例如 root 家目录下的 acpi-test/collect.sh），在从一次性 grub 启动项以 ACPI 启动的 Linux 内核下
# 作为 init= 运行。记录 Linux 对固件 ACPI 表（IORT、MADT ITS、MCFG）和对垫片的识别结果，然后继续运行 /sbin/init。
# 结果：脚本所在目录下的 result-<时间>/。
# 可选环境变量：
#   MSIPROBE_DIR            shimstat.py 所在目录（默认 $HERE/msiprobe；兼容旧名 MSI_PROBE_DIR）
#   ACPI_COLLECT_NIC_MOD    启动后需主动加载的网卡内核模块（默认 r8169；设为空字符串则跳过）
#   ACPI_COLLECT_AUTO_REBOOT 设为 1 时在 8 分钟后（且不存在 $HERE/keep）自动重启，默认关闭避免误重启。
PATH=/usr/sbin:/usr/bin:/sbin:/bin
HERE=$(cd "$(dirname "$0")" && pwd)
mount -t proc proc /proc 2>/dev/null
mount -t sysfs sysfs /sys 2>/dev/null
mount -t devtmpfs devtmpfs /dev 2>/dev/null
mount -o remount,rw /
R=$HERE/result-$(date +%Y%m%d-%H%M%S)
mkdir -p "$R"
exec > "$R/collect.log" 2>&1
set -x
uname -a
cat /proc/cmdline
NIC_MOD=${ACPI_COLLECT_NIC_MOD-r8169}
if [ -n "$NIC_MOD" ]; then
  modprobe "$NIC_MOD" || echo "WARN: modprobe $NIC_MOD failed"
fi
sleep 8
dmesg > "$R/dmesg.txt"
cat /proc/interrupts > "$R/interrupts.txt"
lspci -nnvvv > "$R/lspci.txt" 2>&1
ls -la /sys/firmware/acpi/tables/ > "$R/acpi-tables.txt" 2>&1
mkdir -p "$R/acpi"
for t in IORT APIC MCFG FACP DSDT; do cp "/sys/firmware/acpi/tables/$t" "$R/acpi/" 2>/dev/null || true; done
mount -t efivarfs efivarfs /sys/firmware/efi/efivars 2>/dev/null || true
PROBE_DIR=${MSIPROBE_DIR:-${MSI_PROBE_DIR:-$HERE/msiprobe}}
python3 -I "$PROBE_DIR/shimstat.py" > "$R/shimstat.txt" 2>&1
for d in /sys/bus/pci/devices/*; do
  [ -e "$d" ] || continue
  echo "$(basename "$d") $(cat "$d/vendor") $(cat "$d/device") driver=$(basename "$(readlink "$d/driver" 2>/dev/null)" 2>/dev/null) irq=$(cat "$d/irq") msi_irqs=$(ls "$d/msi_irqs" 2>/dev/null | wc -l)"
done > "$R/pci-msi.txt"
ip -br link > "$R/ip.txt" 2>&1
ip -br addr >> "$R/ip.txt" 2>&1
echo done > "$R/DONE"
sync
# 默认不自动重启，避免误操作触发 8 分钟后强制重启；无人值守时可设 ACPI_COLLECT_AUTO_REBOOT=1 开启
# （且存在 $HERE/keep 时仍取消重启）。
AUTO_REBOOT=${ACPI_COLLECT_AUTO_REBOOT:-0}
if [ "$AUTO_REBOOT" != "1" ] && [ -t 0 ]; then
  printf "Schedule automatic reboot in 8 minutes (cancel via 'touch %s/keep')? [y/N]: " "$HERE" >&2
  IFS= read -r ans || ans=
  case "$ans" in [yY]|[yY][eE][sS]) AUTO_REBOOT=1 ;; esac
fi
if [ "$AUTO_REBOOT" = "1" ]; then
  echo "auto reboot armed (8 min, cancel via $HERE/keep)" >> "$R/collect.log"
  ( sleep 480; [ -e "$HERE/keep" ] || { echo "auto reboot $(date)" >> "$R/collect.log"; sync; systemctl reboot || reboot -f; } ) &
else
  echo "auto reboot disabled (set ACPI_COLLECT_AUTO_REBOOT=1 to enable)" >> "$R/collect.log"
fi
exec /sbin/init
