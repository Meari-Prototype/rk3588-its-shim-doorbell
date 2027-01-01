#!/usr/bin/env python3
"""check2.py：按预设函数名检查 PeilessSec.debug 反汇编中是否出现 FP/SIMD 指令，并列出直接调用目标。

说明：本脚本已被基于可达性分析的 check4.py 替代，仅保留供对照或旧流程兼容。
用法：python3 -I check2.py <PeilessSec.debug> [toolchain-prefix]
需要 aarch64-linux-gnu-objdump（或指定的工具链前缀）。
"""
import re
import subprocess
import sys

if len(sys.argv) < 2:
    sys.exit("usage: python3 -I check2.py <PeilessSec.debug> [toolchain-prefix]")
S = sys.argv[1]
pre = sys.argv[2] if len(sys.argv) > 2 else "aarch64-linux-gnu-"
names = """SpinLock SpinUnlock AtomicIncrement DcacheLine CacheRange IsRam ReadRam64 PublishStats ItsShimLog HwRead HwWrite
SizeMask SignExtend MaskedWrite MaskedRead CleanSecondLevel CleanPropTable ProcessCommand CbaserWritten BaserWritten CwriterWritten
ItsAccess PendTableSize GicrAccess MmioAccess GuestUsesSpEl1 GetReg SetReg ReadGuestInstruction DecodeAndEmulate InjectException
HandleDataAbort HandleSmc ItsShimHandleLower ItsShimPanic ZeroRange PtAlloc PtMap GetDramBanks BuildEl2Tables BuildStage2Tables
ProbeGic InvalidateRange ItsShimEnabled ItsShimCpuIndex ItsShimInitCpu ItsShimSecondaryMain ItsShimIsActive ItsShimInstall
ItsShimVectors ItsShimLaunchPrimary ItsShimSecondaryEntry ItsShimCpuOnEntry ItsShimResumeEntry ItsShimSmcForward
ArmPlatformInitialize ItsShimDecode""".split()
dis = subprocess.run([pre + "objdump", "-d", "--no-show-raw-insn", S],
                     capture_output=True, text=True, check=True).stdout
funcs = {}
cur = None
for line in dis.splitlines():
    m = re.match(r"^([0-9a-f]+) <([^>]+)>:", line)
    if m:
        cur = m.group(2)
        funcs[cur] = []
        continue
    if cur and re.match(r"^\s+[0-9a-f]+:", line):
        funcs[cur].append(line)
simd = re.compile(r"\b(q|v|d|s|h|b)[0-9]{1,2}\b|\bfmov\b|\bmovi\b|\bdup\b|\bst1\b|\bld1\b|\bfcvt|\bscvtf|\bucvtf")
total_bad = 0
for f, body in funcs.items():
    base = re.sub(r"(\.(part|lto_priv|constprop|isra|cold)(\.\d+)?)+$", "", f)
    if base not in names:
        continue
    bad = [l for l in body if simd.search(l.split("\t", 1)[-1])]
    total_bad += len(bad)
    calls = sorted({re.search(r"<([^>]+)>", l).group(1) for l in body if re.search(r"\tbl\s", l) and "<" in l})
    print("%-36s %5d insns  simd=%d  calls=%s" % (f, len(body), len(bad), ",".join(calls)))
    for l in bad[:3]:
        print("      ", l.strip())
if total_bad:
    sys.exit(1)
