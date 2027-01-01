# msi.nsh：UEFI Shell 危险硬件探测脚本。
# 高危警告：仅可在启动操作系统前、确认 ITS 已关闭且 EL2 垫片未运行时执行。
# 本脚本会直接向 GITS_CBASER/BASERn、GICR_PROPBASER/PENDBASER 与 GITS_FCTLR 写入测试值；
# 探测结束时这些寄存器会被清零（不会自动恢复为 ORIG 段记录的原值）。若需继续启动操作系统，
# 请先对照输出中的 ORIG 值确认/恢复，或直接冷重启开发板。
# 使用前请确认 fs1: 为目标板实际的 ESP 盘符（非 fs1: 时须修改本脚本中的盘符）。
# 传入第 1 个参数 %1（例如 Boot0001 对应小端十六进制 0100）时，会改写 NVRAM BootNext 并立即触发 reset。
# 用法：复制到 ESP 根目录，在 UEFI Shell 中切换至对应 ESP 盘符后运行 "msi.nsh [BootNext 小端十六进制值]"。
@echo -off
echo BEGIN >a fs1:\msi.txt
echo ORIG >>a fs1:\msi.txt
mm FE640000 -w 4 -MMIO -n >>a fs1:\msi.txt
mm FE640004 -w 4 -MMIO -n >>a fs1:\msi.txt
mm FE640008 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640020 -w 4 -MMIO -n >>a fs1:\msi.txt
mm FE640080 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640100 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640108 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE660080 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE660100 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680000 -w 4 -MMIO -n >>a fs1:\msi.txt
mm FE680008 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680070 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680078 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE600020 -w 4 -MMIO -n >>a fs1:\msi.txt
echo W-CBASER0-WB-IS >>a fs1:\msi.txt
mm FE640080 3800000000000400 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640080 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-CBASER0-WB-OS >>a fs1:\msi.txt
mm FE640080 3800000000000800 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640080 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-CBASER0-NC-IS >>a fs1:\msi.txt
mm FE640080 800000000000400 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640080 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-CBASER0-DEV-IS >>a fs1:\msi.txt
mm FE640080 400 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640080 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-CBASER0-WBWB-IS >>a fs1:\msi.txt
mm FE640080 38E0000000000400 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640080 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640080 0 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640080 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-BASER0-WB-IS >>a fs1:\msi.txt
mm FE640100 3800000000000400 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640100 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-BASER0-NC-IS >>a fs1:\msi.txt
mm FE640100 800000000000400 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640100 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-BASER0-WB-OS >>a fs1:\msi.txt
mm FE640100 3800000000000800 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640100 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640100 0 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640100 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-BASER1-WB-IS >>a fs1:\msi.txt
mm FE640108 3800000000000400 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640108 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640108 0 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640108 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-PROPBASER-WB-IS >>a fs1:\msi.txt
mm FE680070 78F -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680070 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-PROPBASER-NC-IS >>a fs1:\msi.txt
mm FE680070 48F -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680070 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-PROPBASER-WB-OS >>a fs1:\msi.txt
mm FE680070 B8F -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680070 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-PROPBASER-WBWB-IS >>a fs1:\msi.txt
mm FE680070 70000000000078F -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680070 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680070 0 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680070 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-PENDBASER-WB-IS >>a fs1:\msi.txt
mm FE680078 780 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680078 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-PENDBASER-NC-IS >>a fs1:\msi.txt
mm FE680078 480 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680078 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-PENDBASER-WB-OS >>a fs1:\msi.txt
mm FE680078 B80 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680078 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680078 0 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680078 -w 8 -MMIO -n >>a fs1:\msi.txt
echo W-FCTLR0-DMA >>a fs1:\msi.txt
mm FE640020 800 -w 4 -MMIO -n >>a fs1:\msi.txt
mm FE640020 -w 4 -MMIO -n >>a fs1:\msi.txt
echo W-FCTLR0-DCC >>a fs1:\msi.txt
mm FE640020 80000000 -w 4 -MMIO -n >>a fs1:\msi.txt
mm FE640020 -w 4 -MMIO -n >>a fs1:\msi.txt
echo W-FCTLR0-AEE-UEE-CEE >>a fs1:\msi.txt
mm FE640020 10C -w 4 -MMIO -n >>a fs1:\msi.txt
mm FE640020 -w 4 -MMIO -n >>a fs1:\msi.txt
mm FE640020 0 -w 4 -MMIO -n >>a fs1:\msi.txt
mm FE640020 -w 4 -MMIO -n >>a fs1:\msi.txt
echo W-CBASER1-WB-IS >>a fs1:\msi.txt
mm FE660080 3800000000000400 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE660080 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE660080 0 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE660080 -w 8 -MMIO -n >>a fs1:\msi.txt
echo FINAL >>a fs1:\msi.txt
mm FE640020 -w 4 -MMIO -n >>a fs1:\msi.txt
mm FE640080 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640100 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE640108 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE660080 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680070 -w 8 -MMIO -n >>a fs1:\msi.txt
mm FE680078 -w 8 -MMIO -n >>a fs1:\msi.txt
echo END >>a fs1:\msi.txt
if "%1" == "" then
  echo "Done. Result saved to fs1:\msi.txt. Pass BootNext little-endian hex (e.g. 0100 for Boot0001) to reboot into it."
else
  setvar BootNext -guid 8BE4DF61-93CA-11D2-AA0D-00E098032B8C -bs -rt -nv =%1
  reset
endif
