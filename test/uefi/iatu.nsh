# iatu.nsh：不传参数时仅只读读取 PCIe 段 1-4 的 iATU 出站区域 0 与 1（CFG0/CFG1）、
# 根端口总线号寄存器以及 0x08000000 处的垫片签名，结果写入 fs1:\iatu.txt。
# 警告：传入第 1 个参数 %1（例如 Boot0001 对应小端十六进制 0100）时，会直接改写 NVRAM BootNext 并立即触发 reset。
# 使用前请确认 fs1: 为目标板实际的 ESP 盘符（非 fs1: 时须修改本脚本中的盘符）。
# 用法：复制到 ESP 根目录，在 UEFI Shell 中切换至对应 ESP 盘符后运行 "iatu.nsh [BootNext 小端十六进制值]"。
@echo -off
echo BEGIN >a fs1:\iatu.txt
echo SHIM >>a fs1:\iatu.txt
mm 8000000 -w 8 -n >>a fs1:\iatu.txt
echo SEG1 BUSNUM >>a fs1:\iatu.txt
mm A40400018 -w 4 -MMIO -n >>a fs1:\iatu.txt
echo SEG1 REGION0 CTRL1 CTRL2 LBASE UBASE LIMIT LTARGET UTARGET >>a fs1:\iatu.txt
mm A40700000 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40700004 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40700008 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A4070000C -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40700010 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40700014 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40700018 -w 4 -MMIO -n >>a fs1:\iatu.txt
echo SEG1 REGION1 CTRL1 CTRL2 LBASE UBASE LIMIT LTARGET UTARGET >>a fs1:\iatu.txt
mm A40700200 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40700204 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40700208 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A4070020C -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40700210 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40700214 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40700218 -w 4 -MMIO -n >>a fs1:\iatu.txt
echo SEG2 BUSNUM >>a fs1:\iatu.txt
mm A40800018 -w 4 -MMIO -n >>a fs1:\iatu.txt
echo SEG2 REGION0 CTRL1 CTRL2 LBASE UBASE LIMIT LTARGET UTARGET >>a fs1:\iatu.txt
mm A40B00000 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40B00004 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40B00008 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40B0000C -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40B00010 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40B00014 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40B00018 -w 4 -MMIO -n >>a fs1:\iatu.txt
echo SEG2 REGION1 CTRL1 CTRL2 LBASE UBASE LIMIT LTARGET UTARGET >>a fs1:\iatu.txt
mm A40B00200 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40B00204 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40B00208 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40B0020C -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40B00210 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40B00214 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40B00218 -w 4 -MMIO -n >>a fs1:\iatu.txt
echo SEG3 BUSNUM >>a fs1:\iatu.txt
mm A40C00018 -w 4 -MMIO -n >>a fs1:\iatu.txt
echo SEG3 REGION0 CTRL1 CTRL2 LBASE UBASE LIMIT LTARGET UTARGET >>a fs1:\iatu.txt
mm A40F00000 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40F00004 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40F00008 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40F0000C -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40F00010 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40F00014 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40F00018 -w 4 -MMIO -n >>a fs1:\iatu.txt
echo SEG3 REGION1 CTRL1 CTRL2 LBASE UBASE LIMIT LTARGET UTARGET >>a fs1:\iatu.txt
mm A40F00200 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40F00204 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40F00208 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40F0020C -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40F00210 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40F00214 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A40F00218 -w 4 -MMIO -n >>a fs1:\iatu.txt
echo SEG4 BUSNUM >>a fs1:\iatu.txt
mm A41000018 -w 4 -MMIO -n >>a fs1:\iatu.txt
echo SEG4 REGION0 CTRL1 CTRL2 LBASE UBASE LIMIT LTARGET UTARGET >>a fs1:\iatu.txt
mm A41300000 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A41300004 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A41300008 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A4130000C -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A41300010 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A41300014 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A41300018 -w 4 -MMIO -n >>a fs1:\iatu.txt
echo SEG4 REGION1 CTRL1 CTRL2 LBASE UBASE LIMIT LTARGET UTARGET >>a fs1:\iatu.txt
mm A41300200 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A41300204 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A41300208 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A4130020C -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A41300210 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A41300214 -w 4 -MMIO -n >>a fs1:\iatu.txt
mm A41300218 -w 4 -MMIO -n >>a fs1:\iatu.txt
echo END >>a fs1:\iatu.txt
if "%1" == "" then
  echo "Done. Result saved to fs1:\iatu.txt. Pass BootNext little-endian hex (e.g. 0100 for Boot0001) to reboot into it."
else
  setvar BootNext -guid 8BE4DF61-93CA-11D2-AA0D-00E098032B8C -bs -rt -nv =%1
  reset
endif
