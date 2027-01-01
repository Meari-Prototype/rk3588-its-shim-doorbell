#!/usr/bin/env python3
# varstore.py：遍历 SPI flash 里的 UEFI 变量区（只读），报告每条记录：
# 状态、名字、大小，以及空闲区之前任何不是格式正确记录的内容。
# 用法：python3 -I varstore.py [设备，默认 /dev/mtd0] [偏移，默认 0x7c0000]
# 可选环境变量：VARSTORE_DEV、VARSTORE_OFFSET
import os
import struct
import sys
import uuid

dev = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("VARSTORE_DEV", "/dev/mtd0")
off = int(sys.argv[2], 0) if len(sys.argv) > 2 else int(os.environ.get("VARSTORE_OFFSET", "0x7c0000"), 0)
if off < 0:
    sys.exit("ERROR: offset must be >= 0 (got 0x%x)" % off)

with open(dev, "rb") as f:
    f.seek(off)
    hdr = f.read(0x48)
    if len(hdr) < 0x48:
        sys.exit("ERROR: short read at %s+0x%x (%d bytes)" % (dev, off, len(hdr)))
    fvlen, sig, attr, hlen = struct.unpack_from("<Q4sIH", hdr, 0x20)
    if sig != b"_FVH":
        sys.exit("ERROR: no _FVH header at %s+0x%x (got %r)" % (dev, off, sig))
    if hlen < 0x48 or fvlen < hlen + 28:
        sys.exit("ERROR: invalid FV header/length at %s+0x%x (fvlen=0x%x, hlen=0x%x)" % (dev, off, fvlen, hlen))
    f.seek(off)
    fv = f.read(fvlen)
if len(fv) != fvlen:
    sys.exit("ERROR: short FV read at %s+0x%x (got 0x%x, expected 0x%x)" % (dev, off, len(fv), fvlen))

vs = hlen                                  # VARIABLE_STORE_HEADER 紧跟在 FV 头后面
vguid = uuid.UUID(bytes_le=fv[vs:vs + 16])
vsize, vfmt, vstate = struct.unpack_from("<IBB", fv, vs + 16)
auth = str(vguid).lower() == "aaf32c78-947b-439a-a180-2e144ec37792"
print("FV length 0x%x, header 0x%x; store %s size 0x%x format 0x%x state 0x%x (%s)" % (
    fvlen, hlen, vguid, vsize, vfmt, vstate, "authenticated" if auth else "plain"))
p = vs + 28
end = vs + vsize
if vsize < 28 or end > len(fv):
    sys.exit("ERROR: variable store size 0x%x out of FV bounds (fvlen=0x%x, vs=0x%x)" % (vsize, len(fv), vs))

n = {"added": 0, "deleted": 0, "other": 0}
STATES = {0x3F: "added", 0x3E: "added, in deleted transition", 0x3C: "deleted", 0x3D: "deleted (from transition)"}
last = None
while p + 4 <= end:
    sid, state = struct.unpack_from("<HB", fv, p)
    if sid == 0xFFFF:
        rest = fv[p:end]
        print("free space from store offset 0x%x (%d bytes), all 0xFF: %s" % (p - vs, len(rest), rest.count(0xFF) == len(rest)))
        if rest.count(0xFF) != len(rest):
            nz = next(i for i, b in enumerate(rest) if b != 0xFF)
            print("  NOT ERASED: first non-0xFF byte at store offset 0x%x: %s" % (p - vs + nz, rest[nz:nz + 32].hex()))
        break
    if sid != 0x55AA:
        print("BAD RECORD at store offset 0x%x: start id 0x%04x, bytes %s (previous record: %s)" % (p - vs, sid, fv[p:p + 32].hex(), last))
        break
    hdr_sz = 60 if auth else 32
    if p + hdr_sz > end:
        print("TRUNCATED RECORD HEADER at store offset 0x%x (need %d bytes, %d left)" % (p - vs, hdr_sz, end - p))
        break
    if auth:
        attrs, mono = struct.unpack_from("<IQ", fv, p + 4)
        pk, ns, ds = struct.unpack_from("<III", fv, p + 4 + 4 + 8 + 16)
        g = p + 4 + 4 + 8 + 16 + 12
    else:
        attrs, ns, ds = struct.unpack_from("<III", fv, p + 4)
        g = p + 16
    if p + hdr_sz + ns + ds > end:
        print("TRUNCATED RECORD PAYLOAD at store offset 0x%x (name=%d data=%d, %d left)" % (p - vs, ns, ds, end - (p + hdr_sz)))
        break
    guid = uuid.UUID(bytes_le=fv[g:g + 16])
    name = fv[p + hdr_sz:p + hdr_sz + ns].decode("utf-16-le", "replace").rstrip("\0")
    st = STATES.get(state, "state 0x%02x" % state)
    key = "added" if state in (0x3F, 0x3E) else "deleted" if state in (0x3C, 0x3D) else "other"
    n[key] += 1
    if key != "deleted":
        print("  0x%05x %-28s %-24s %s attr 0x%x data %d" % (p - vs, st, name, str(guid)[:8], attrs, ds))
    last = "%s at 0x%x" % (name, p - vs)
    p = (p + hdr_sz + ns + ds + 3) & ~3
print("records: %d live, %d deleted, %d other" % (n["added"], n["deleted"], n["other"]))
