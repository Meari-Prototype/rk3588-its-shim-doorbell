#!/usr/bin/env python3
# check4.py：离线检查 PeilessSec.debug 中的 EL2 代码：从各 EL2 入口出发，在反汇编中
# 沿每条直接跳转（bl/b/b.cond/cbz/tbz 到某个符号）遍历，对每个可达函数报告：所在源文件、大小、其中的
# FP/SIMD 指令，以及对不在 ItsShimLib 中的函数的调用。无法跟踪的间接跳转（blr/br）单独列出。源文件取自
# addr2line；调试信息中缺失时（RELEASE 版 LTO 编译的库函数），按名称判断：函数定义在库的 .c 文件中
# （static inline 在 .h 中），且 ELF 中所有同名符号（编译器后缀如 .part.0、.lto_priv.0 不计）均为从根可达
# 的函数，避免误认别处的同名函数；此类情况标为 "(by name)"。
# 发现缺失入口、FP/SIMD 指令或跳出 ItsShimLib 时以退出码 1 结束。
# 用法：python3 -I check4.py <PeilessSec.debug> <ItsShimVectors.S> [objdump 前缀，默认 aarch64-linux-gnu-]
import os
import re
import subprocess
import sys

if len(sys.argv) < 3:
    sys.exit("usage: python3 -I check4.py <PeilessSec.debug> <ItsShimVectors.S> [toolchain-prefix]")
elf = sys.argv[1]
with open(sys.argv[2], encoding="utf-8") as fh:
    asm_src = fh.read()
asm_labels = (set(re.findall(r"(?m)^\s*([A-Za-z_]\w*):", asm_src)) |
              set(re.findall(r"ASM_FUNC\s*\(\s*(\w+)\s*\)", asm_src)) |
              set(re.findall(r"(?m)^ASM_PFX\((\w+)\):", asm_src)))
libdir = os.path.dirname(os.path.dirname(os.path.abspath(sys.argv[2])))
cdefs = {}
for fn in sorted(os.listdir(libdir), key=lambda n: (not n.endswith(".c"), n)):
    if fn.endswith((".c", ".h")):
        with open(os.path.join(libdir, fn), encoding="utf-8") as fh:
            content = fh.read()
        for name in re.findall(r"(?m)^([A-Za-z_]\w*) \(\s*$", content):
            cdefs.setdefault(name, fn)


def base(name):
    return re.sub(r"(\.(part|lto_priv|constprop|isra|cold)(\.\d+)?)+$", "", name)


pre = sys.argv[3] if len(sys.argv) > 3 else "aarch64-linux-gnu-"
ROOTS = ["ItsShimVectors", "ItsShimCpuOnEntry", "ItsShimResumeEntry", "ItsShimHandleLower", "ItsShimPanic",
         "ItsShimSecondaryMain", "ItsShimSmcForward", "ItsShimInitCpu"]
dis = subprocess.run([pre + "objdump", "-d", "--no-show-raw-insn", elf],
                     capture_output=True, text=True, check=True).stdout
funcs, addr, cur = {}, {}, None
for line in dis.splitlines():
    m = re.match(r"^([0-9a-f]+) <([^>]+)>:", line)
    if m:
        cur = m.group(2)
        funcs[cur] = []
        addr[cur] = int(m.group(1), 16)
        continue
    if cur and re.match(r"^\s+[0-9a-f]+:", line):
        funcs[cur].append(line.split(":", 1)[1].strip())
symaddrs = {}
nm_out = subprocess.run([pre + "nm", elf], capture_output=True, text=True, check=True).stdout
for line in nm_out.splitlines():
    p = line.split()
    if len(p) == 3:
        symaddrs.setdefault(base(p[2]), set()).add(int(p[0], 16))


def srcfile(name):
    out = subprocess.run([pre + "addr2line", "-e", elf, hex(addr[name])],
                         capture_output=True, text=True, check=True).stdout.strip()
    src = out.split(":")[0]
    if (not src or src.startswith("?")) and base(name) in cdefs and symaddrs.get(base(name), set()) <= {addr[f] for f in seen}:
        src = "ItsShimLib/%s (by name)" % cdefs[base(name)]
    return src


simd = re.compile(r"\b(q|v|d|s|h|b)[0-9]{1,2}\b|\bfmov\b|\bmovi\b|\bdup\b|\bst1\b|\bld1\b|\bfcvt|\bscvtf|\bucvtf")
branch = re.compile(r"^(bl|b|b\.\w+|cbn?z|tbn?z)\s.*<([^>+]+)(\+0x[0-9a-f]+)?>")
seen, todo, bad = set(), [r for r in ROOTS if r in funcs], 0
missing = [r for r in ROOTS if r not in funcs]
while todo:
    f = todo.pop()
    if f in seen:
        continue
    seen.add(f)
    for ins in funcs.get(f, []):
        m = branch.match(ins)
        if m and m.group(2) in funcs and m.group(2) not in seen:
            todo.append(m.group(2))
for f in sorted(seen, key=lambda n: addr[n]):
    body = funcs[f]
    src = srcfile(f)
    s = [i for i in body if simd.search(i)]
    ind = [i for i in body if re.match(r"^(blr|br)\s", i)]
    out = sorted({branch.match(i).group(2) for i in body if branch.match(i) and branch.match(i).group(1) == "bl"})
    if f in asm_labels:
        src = "ItsShimLib/AArch64/ItsShimVectors.S"
    foreign = "ItsShimLib" not in src
    flag = []
    if s:
        flag.append("SIMD x%d" % len(s))
    if foreign:
        flag.append("NOT ItsShimLib")
    if ind:
        flag.append("indirect x%d" % len(ind))
    bad += bool(s or foreign)
    print("%-34s %5d insns  %-26s %s  calls=%s" % (f, len(body), "/".join(src.split("/")[-2:]), " ".join(flag) or "ok", ",".join(out)))
    for i in (s + ind)[:3]:
        print("      ", i)
print("roots missing: %s" % (", ".join(missing) or "none"))
print("%d functions reached, %d with FP/SIMD or outside ItsShimLib" % (len(seen), bad))
if bad > 0 or missing:
    sys.exit(1)
