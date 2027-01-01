#!/usr/bin/env python3
# dbiread.py：只读地转储段 2 控制器 DBI 的配置头与端口逻辑区（0x700-0x9FF），看 DWC 版本与 iMSI 寄存器是否存在。
import mmap, os, struct
DBI = 0xA40800000
fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
m = mmap.mmap(fd, 0x1000, mmap.MAP_SHARED, mmap.PROT_READ, offset=DBI)
def r(o): return struct.unpack_from("<I", m, o)[0]
print("cfg 0x00 %08x 0x04 %08x 0x08 %08x 0x10(BAR0) %08x 0x18(bus) %08x 0x20(memwin) %08x" % (r(0), r(4), r(8), r(0x10), r(0x18), r(0x20)))
for o in range(0x700, 0xA00, 0x10):
    vals = [r(o + i) for i in range(0, 16, 4)]
    if any(vals):
        print("%03x: %s" % (o, " ".join("%08x" % v for v in vals)))
print("VERSION_NUMBER(0x8F8) %08x VERSION_TYPE(0x8FC) %08x MISC_CONTROL_1(0x8BC) %08x" % (r(0x8F8), r(0x8FC), r(0x8BC)))
m.close(); os.close(fd)
