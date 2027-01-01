#!/usr/bin/env python3
# stack-usage-bin.py：对 ITS 垫片做第二次、独立的栈检查，基于链接后的二进制（已做 LTO，
# 内联情况是真实的）：反汇编 PeilessSec.dll，从每个函数的序言（stp ... [sp, #-N]!、str ... [sp, #-N]!、
# sub sp, sp, #N，兼容十进制与十六进制立即数）读出栈调整量和它的直接调用（bl/尾调用 b），从各 EL2 入口走最坏路径。
# 列出 EL2 代码能到达的每个函数，并标出无法静态跟踪的间接调用（blr）与反汇编中缺失的目标符号。
# 限制：仅扫描每个函数前 12 条指令的序言栈分配；若存在函数体中段动态扩栈，需结合 stack-usage.sh 交叉核对。
# 用法：stack-usage-bin.py <PeilessSec.dll> [objdump]
import re
import subprocess
import sys

if len(sys.argv) < 2:
    sys.exit("usage: python3 -I stack-usage-bin.py <PeilessSec.dll> [objdump]")
dll = sys.argv[1]
objdump = sys.argv[2] if len(sys.argv) > 2 else "aarch64-linux-gnu-objdump"
out = subprocess.run([objdump, "-d", "--no-show-raw-insn", dll], capture_output=True, text=True, check=True).stdout
funcs, cur = {}, None
for line in out.splitlines():
    m = re.match(r"^([0-9a-f]+) <([^>]+)>:$", line)
    if m:
        cur = m.group(2)
        funcs[cur] = {"insns": []}
        continue
    m = re.match(r"^\s+[0-9a-f]+:\s+(\S+)\s*(.*)$", line)
    if m and cur:
        funcs[cur]["insns"].append((m.group(1), m.group(2)))


def frame(insns):
    total = 0
    for op, args in insns[:12]:
        m = re.match(r".*\[sp, #-(0x[0-9a-fA-F]+|\d+)\]!", args)
        if op in ("stp", "str") and m:
            total += int(m.group(1), 0)
        m = re.match(r"sp, sp, #(0x[0-9a-fA-F]+|\d+)", args)
        if op == "sub" and m:
            total += int(m.group(1), 0)
    return total


def callees(insns):
    c, ind = set(), False
    for op, args in insns:
        if op == "bl" or (op == "b" and "<" in args and "+" not in args):
            m = re.search(r"<([^>+]+)>", args)
            if m:
                c.add(m.group(1))
        if op == "blr":
            ind = True
    return c, ind


info = {f: (frame(v["insns"]),) + callees(v["insns"]) for f, v in funcs.items()}
missing_syms = set()


def worst(f, seen=()):
    if f in seen:
        return (10**9, [f, "(recursion)"])
    if f not in info:
        missing_syms.add(f)
        return (0, [f + "(MISSING)"])
    fr, cs, _ = info[f]
    best = (0, [])
    for c in cs:
        if c == f:
            continue
        w = worst(c, seen + (f,))
        if w[0] > best[0]:
            best = w
    return (fr + best[0], [f] + best[1])


def reach(f, acc):
    if f in acc:
        return
    acc.add(f)
    if f not in info:
        missing_syms.add(f)
        return
    for c in info[f][1]:
        reach(c, acc)


FRAME = 288
allr = set()
for entry in ("ItsShimHandleLower", "ItsShimSecondaryMain", "ItsShimPanic"):
    if entry not in info:
        print(entry, "not in the binary (inlined?)")
        continue
    w, path = worst(entry)
    print(f"{entry}: {w} bytes in C, {w + FRAME} with the exception frame; deepest path: " +
          " -> ".join(f"{p}({info.get(p, (0,))[0]})" for p in path))
    reach(entry, allr)
print("reachable from EL2:", ", ".join(f"{f}({info[f][0]}{',blr' if info[f][2] else ''})" for f in sorted(allr) if f in info))
if missing_syms:
    print("WARNING: missing callee symbols (treated as 0 bytes):", ", ".join(sorted(missing_syms)))
