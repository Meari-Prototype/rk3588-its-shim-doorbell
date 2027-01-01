#!/usr/bin/env python3
"""只读转储 RK3588 上 GIC-600 RAS（GICT）的错误记录。

对每条错误记录，打印按 GIC-600 TRM r1p6 的位名称（表 4-47：RP [15]、CFI [8]、
UE [4]、FI [3]、UI [2]）解码的 GICT_ERR<n>CTLR 和 GICT_ERR<n>STATUS，然后打印
GICT_ERRIRQCR0/1（fault_int / err_int 的内部 SPI 路由，0 = 不路由）和 GICT_ERRGSR。

只有记录的 CTLR 里置了 FI、UI 或 CFI 时才会产生 fault_int 和 err_int；ERRIRQCR
只是另外把它们作为 SPI 在内部投递。记录 0 上 UE = 1 会把错误的寄存器访问变成
外部中止。

只读。GICT 是 GICD 之后的第三个 64 KB 页（0xFE620000）；它不是 GICA
（0xFE610000），GICA 不能读。

用法：python3 -I gict-ras.py
"""
import mmap
import os
import struct
import sys

GICT = 0xFE620000
RECORDS = 15


def ctlr_bits(v):
    names = [(15, "RP"), (8, "CFI"), (4, "UE"), (3, "FI"), (2, "UI")]
    return " ".join("%s=%d" % (n, (v >> b) & 1) for b, n in names)


try:
    fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
except OSError as e:
    sys.exit("can't open /dev/mem: %s" % e)

mem = None
try:
    mem = mmap.mmap(fd, 0x10000, mmap.MAP_SHARED, mmap.PROT_READ, offset=GICT)

    def rd64(off):
        return struct.unpack_from("<Q", mem, off)[0]

    gsr = rd64(0xE000)
    print("GICT_ERRGSR      0x%016x  (valid records: %s)" % (
        gsr, ",".join(str(n) for n in range(RECORDS) if gsr >> n & 1) or "none"))
    for n in range(RECORDS):
        ctlr = rd64(n * 64 + 0x08)
        status = rd64(n * 64 + 0x10)
        print("record %2d  CTLR 0x%016x  %s  STATUS 0x%016x%s" % (
            n, ctlr, ctlr_bits(ctlr), status,
            "  (V=1)" if status >> 30 & 1 else ""))
    for i, name in ((0, "fault_int"), (1, "err_int")):
        v = rd64(0xE800 + i * 8)
        print("GICT_ERRIRQCR%d (%s)  0x%016x  SPIID=%d%s" % (
            i, name, v, v & 0x3FF, "  (not routed internally)" if (v & 0x3FF) == 0 else ""))
    any_int = any(rd64(n * 64 + 0x08) & ((1 << 8) | (1 << 3) | (1 << 2)) for n in range(RECORDS))
    print("records that can raise fault_int/err_int: %s" % ("some" if any_int else "none (FI=UI=CFI=0 everywhere)"))
finally:
    if mem is not None:
        mem.close()
    os.close(fd)
