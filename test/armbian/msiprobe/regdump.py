#!/usr/bin/env python3
# regdump.py：只读地转储本次研究关心的寄存器（经 /dev/mem）。不读 GICA 页（0xFE610000-0xFE61FFFF）。
#   ITS0/ITS1 控制帧、段 2 控制器（pcie@fe170000）DBI 里 DWC iMSI 那组寄存器、GICD 里 PCIe 段 2 那几条 SPI 的状态、PHP_GRF 的 ITS_TADDR。
import mmap, os, struct, sys

def rd(pa, width=4):
    fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
    base = pa & ~0xFFF
    m = mmap.mmap(fd, 0x1000, mmap.MAP_SHARED, mmap.PROT_READ, offset=base)
    off = pa - base
    if width == 8:
        v = struct.unpack_from("<I", m, off)[0] | (struct.unpack_from("<I", m, off + 4)[0] << 32)
    else:
        v = struct.unpack_from("<I", m, off)[0]
    m.close(); os.close(fd)
    return v

def dt_u32(path):
    with open(path, "rb") as f:
        b = f.read()
    return [struct.unpack(">I", b[i:i + 4])[0] for i in range(0, len(b), 4)]

ITS = {"ITS0": 0xFE640000, "ITS1": 0xFE660000}
for name, b in ITS.items():
    print("== %s @%#x" % (name, b))
    print("  GITS_CTLR   %08x" % rd(b + 0x0))
    print("  GITS_IIDR   %08x" % rd(b + 0x4))
    print("  GITS_TYPER  %016x" % rd(b + 0x8, 8))
    print("  GITS_FCTLR  %08x" % rd(b + 0x20))
    print("  GITS_OPR    %016x" % rd(b + 0x28, 8))
    print("  GITS_OPSR   %016x" % rd(b + 0x30, 8))
    print("  GITS_CBASER %016x" % rd(b + 0x80, 8))
    print("  GITS_CWRITER %016x  CREADR %016x" % (rd(b + 0x88, 8), rd(b + 0x90, 8)))
    for i in range(3):
        print("  GITS_BASER%d %016x" % (i, rd(b + 0x100 + 8 * i, 8)))

print("== PHP_GRF ITS_TADDR0/1 %05x %05x" % (rd(0xFD5B0028), rd(0xFD5B002C)))

node = "/proc/device-tree/pcie@fe170000"
names = open(node + "/reg-names", "rb").read().split(b"\0")
reg = dt_u32(node + "/reg")
regs = {}
for i, n in enumerate(n for n in names if n):
    a = (reg[4 * i] << 32) | reg[4 * i + 1]
    s = (reg[4 * i + 2] << 32) | reg[4 * i + 3]
    regs[n.decode()] = (a, s)
    print("== %s reg %s = %#x size %#x" % (node, n.decode(), a, s))
dbi = regs["pcie-dbi"][0]
print("== seg2 DBI iMSI (DBI %#x)" % dbi)
print("  MSI_ADDR_LO %08x  MSI_ADDR_HI %08x" % (rd(dbi + 0x820), rd(dbi + 0x824)))
for g in range(8):
    o = 0x828 + 12 * g
    print("  group%d EN %08x MASK %08x STATUS %08x" % (g, rd(dbi + o), rd(dbi + o + 4), rd(dbi + o + 8)))
print("  MSI_GPIO_IO %08x" % rd(dbi + 0x888))
irqs = dt_u32(node + "/interrupts")
print("  DT interrupts:", " ".join("SPI%d" % irqs[i + 1] for i in range(0, len(irqs), 3)),
      "names:", open(node + "/interrupt-names", "rb").read().replace(b"\0", b" ").decode())
apb = regs["pcie-apb"][0]
print("== seg2 CLIENT (APB %#x)" % apb)
for off, n in [(0x4, "INTR_STATUS_MSG_RX"), (0x8, "INTR_STATUS_LEGACY"), (0xC, "INTR_STATUS_ERR"), (0x10, "INTR_STATUS_MISC"),
               (0x14, "INTR_STATUS_PMC"), (0x18, "INTR_MASK_MSG_RX"), (0x1C, "INTR_MASK_LEGACY"), (0x20, "INTR_MASK_ERR"),
               (0x24, "INTR_MASK_MISC"), (0x28, "INTR_MASK_PMC"), (0x200, "AXI_MSTR_MISC_CON")]:
    print("  %-18s %08x" % (n, rd(apb + off)))
GICD = 0xFE600000
print("== GICD for INTID 256-287 (seg2 lines 271-275)")
print("  ISENABLER8 %08x ISPENDR8 %08x ISACTIVER8 %08x" % (rd(GICD + 0x100 + 32), rd(GICD + 0x200 + 32), rd(GICD + 0x300 + 32)))
print("  ICFGR16 %08x ICFGR17 %08x" % (rd(GICD + 0xC00 + 64), rd(GICD + 0xC00 + 68)))
