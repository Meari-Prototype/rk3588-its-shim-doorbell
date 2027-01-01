#!/usr/bin/env python3
"""fvcheck.py：通过 /dev/mem 读垫片为固件卷建的 stage 2 第 3 级页表（垫片内存
偏移 0x2C000，4 页；状态布局 v5 及之后），把每个描述符与 ItsShimInstall.c 建的内容核对：ExitBootServices 调用过
ITS_SHIM_HVC_PROTECT_FIRMWARE 之后，卷内各页（0x200000-0x6FFFFF）对 EL1/EL0 只读、不可执行
（S2_RO_PAGE = BIT54 | 0x77F），之前可读写（S2_NORMAL_PAGE = 0x7FF）；这些 2 MB 块的其余部分
（0x700000-0x7FFFFF）可读写；第四张表不用（为零）。每类打印一行，并打印不属于任何一类的描述符。
发现签名/版本不符或 unexpected 描述符时以退出码 1 结束。
用法（root）：python3 -I fvcheck.py [base，默认 0x08000000]"""
import mmap
import os
import struct
import sys

SHIM = int(sys.argv[1], 0) if len(sys.argv) > 1 else 0x08000000
L3FV, PAGES = 0x2C000, 4
FV_BASE, FV_END, L3_BASE = 0x200000, 0x700000, 0x200000
RO, RW = (1 << 54) | 0x77F, 0x7FF

try:
    fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
except OSError as e:
    sys.exit("can't open /dev/mem: %s" % e)

sig = None
m = None
try:
    sig = mmap.mmap(fd, 0x1000, mmap.MAP_SHARED, mmap.PROT_READ, offset=SHIM)
    magic, version = struct.unpack_from("<8sI", sig, 0)
    print("state signature %r, version %d" % (magic, version))
    if magic != b"RKITSHIM":
        sys.exit("ERROR: unexpected shim signature at 0x%x (got %r, expected b'RKITSHIM')" % (SHIM, magic))
    if version < 5:
        sys.exit("ERROR: shim state v%d < 5 (stage 2 L3 FV table layout requires v5+)" % version)
    m = mmap.mmap(fd, PAGES * 0x1000, mmap.MAP_SHARED, mmap.PROT_READ, offset=SHIM + L3FV)
    count, bad = {}, []
    for i in range(PAGES * 512):
        d = struct.unpack_from("<Q", m, i * 8)[0]
        pa = L3_BASE + (i << 12)
        if i >= 3 * 512:
            kind = "unused table: zero" if d == 0 else None
        elif FV_BASE <= pa < FV_END:
            kind = {pa | RO: "volume page: read-only", pa | RW: "volume page: read-write"}.get(d)
        else:
            kind = "outside the volume: read-write" if d == pa | RW else None
        if kind is None:
            bad.append((pa, d))
        else:
            count[kind] = count.get(kind, 0) + 1
finally:
    if m is not None:
        m.close()
    if sig is not None:
        sig.close()
    os.close(fd)

for k, v in sorted(count.items()):
    print("%5d  %s" % (v, k))
print("%5d  unexpected" % len(bad))
for pa, d in bad[:16]:
    print("       page 0x%08x: descriptor 0x%016x" % (pa, d))
if bad:
    sys.exit(1)
