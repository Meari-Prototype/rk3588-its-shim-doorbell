#!/usr/bin/env python3
"""比较两个切块 FIT 的 UEFI 部分（edk2、edk2-1、edk2-2……）：统计不同的字节数并显示上下文。
用法：python3 -I fvdiff.py a.itb b.itb   （需要 fdtget；数据起点由存储的哈希确定）"""
import hashlib
import subprocess
import sys

if len(sys.argv) != 3:
    sys.exit("usage: python3 -I fvdiff.py <a.itb> <b.itb>")


def fdtget(itb, node, prop, kind="u"):
    r = subprocess.run(["fdtget", "-t", kind, itb, node, prop], capture_output=True, text=True)
    return r.stdout.strip() if r.returncode == 0 else None


def fv(itb):
    with open(itb, "rb") as f:
        blob = f.read()
    if len(blob) < 8:
        sys.exit("%s: file too short to be a FIT image" % itb)
    hdr = int.from_bytes(blob[4:8], "big")
    out = b""
    i = 0
    while True:
        node = "/images/" + ("edk2" if i == 0 else "edk2-%d" % i)
        size_s = fdtget(itb, node, "data-size")
        if size_s is None:
            break
        off_s = fdtget(itb, node, "data-offset")
        hash_s = fdtget(itb, node + "/hash", "value", "x")
        if off_s is None:
            sys.exit("%s: missing data-offset" % node)
        if hash_s is None:
            sys.exit("%s: missing hash/value" % node)
        size, off = int(size_s), int(off_s)
        want = bytes.fromhex("".join(w.zfill(8) for w in hash_s.split()))
        for a in (4, 0x200, 0x1000):
            s = ((hdr + a - 1) & ~(a - 1)) + off
            chunk = blob[s:s + size]
            if len(chunk) == size and hashlib.sha256(chunk).digest() == want:
                out += chunk
                break
        else:
            sys.exit("no data for " + node)
        i += 1
    if i == 0:
        sys.exit("no /images/edk2 node found in " + itb)
    return out


a, b = fv(sys.argv[1]), fv(sys.argv[2])
common = min(len(a), len(b))
diff = [i for i in range(common) if a[i] != b[i]]
tail_diff = abs(len(a) - len(b))
print("sizes %s %s differing bytes %d (tail length diff %d)" % (hex(len(a)), hex(len(b)), len(diff) + tail_diff, tail_diff))
if tail_diff:
    print("WARNING: image lengths differ (%d vs %d bytes)" % (len(a), len(b)))
runs = []
for i in diff:
    if runs and i - runs[-1][1] <= 16:
        runs[-1][1] = i
    else:
        runs.append([i, i])
print("runs", len(runs))
MAX_RUNS = 25
for s, e in runs[:MAX_RUNS]:
    ctx = slice(max(0, s - 8), e + 9)
    print("0x%06x-0x%06x  a=%s  b=%s" % (s, e, a[ctx].hex()[:64], b[ctx].hex()[:64]))
    pa = bytes(c if 32 <= c < 127 else 46 for c in a[ctx])
    pb = bytes(c if 32 <= c < 127 else 46 for c in b[ctx])
    print("    a=%r\n    b=%r" % (pa[:48], pb[:48]))
if len(runs) > MAX_RUNS:
    print("... (%d more runs truncated)" % (len(runs) - MAX_RUNS))
