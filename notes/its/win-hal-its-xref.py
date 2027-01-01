#!/usr/bin/env python3
"""notes/its：离线扫描 ntkrnlmp.exe（ARM64）的交叉引用，用于 GIC ITS / LPI 分析。

只读；需要 capstone 和 pefile。对可执行节做线性扫描：
  * 按寄存器跟踪 ADRP 页（遇到 pacibsp/ret 复位，寄存器被覆盖时作废）
    -> 报告命中目标 VA 的加载/存储/加法。
  * 对目标函数的 BL。
  * 给定 VA 范围内的任何 DC/IC/SYS（缓存维护）指令。
输出行："<site VA> <kind> <target name> <insn>"。各位置所属的函数名
之后用 cdb `ln` 解析（见 win-hal-its-dump.ps1）。

用法：python -P win-hal-its-xref.py <ntkrnlmp.exe> > win-hal-its-xref.txt
（win-hal-its-xref.txt 为运行后生成的产物，未随仓库提交。）
限制：DATA/CALLS/DC_RANGE 中的虚拟地址针对特定内核构建，换用其他版本时需同步更新。
"""
import re
import sys

import capstone
import pefile

BASE = 0x140000000

DATA = {
    0x140DD35AC: 'HalpGic3LpiSupported',
    0x140DD35AD: 'HalpGic3EspiSupported',
    0x140DD35B4: 'HalpGic3PersistedGicData',
    0x140DD35C0: 'HalpGic3BootWithoutIts',
    0x140DD35C1: 'HalpGic3PersistedGicDataFromHw',
    0x140DD35C2: 'HalpGic3ItsRequired',
    0x140DD35C3: 'HalpGic3SingleSecurityState',
    0x140DD3454: 'HalpItsRedistributorCount',
    0x140DD3458: 'HalpItsRemapInfo',
    0x140DD3460: 'HalpItsExtensionInitialized',
    0x140DD3468: 'HalpItsIort',
    0x140DD3470: 'HalpItsRedistributorInfo',
    0x140C08218: 'HalpItsReadableRanges',
}
CALLS = {
    0x1404AFE88: 'HalpItsDiscover',
    0x1404A9B30: 'HalpGic3Discover',
    0x1404B0530: 'HalpItsInitialize',
    0x140B3C688: 'ExtEnvRegisterIommu',
    0x1404B0110: 'HalpItsExecuteCommand',
}
# 对 CALLS 里的目标，函数指针式的引用（adrp+add）也报告
DC_RANGE = (0x1404A7000, 0x1404B1000)   # HalpGic3* .. HalpIts* 的代码

STORE_LIKE = re.compile(r'^(st|cmp|cmn|tst|cb|tb|b\.|b$|bl$|br|blr|ret|ccmp|ccmn|prfm|dmb|dsb|isb|msr|nop|hint|yield|pac|aut|csdb|brk|udf|ld.*\]!$)')
MEM = re.compile(r'^\w+, (?:\w+, )?\[(x\d+|sp)(?:, #(-?0x[0-9a-f]+|-?\d+))?\]!?$')
ADD = re.compile(r'^(x\d+), (x\d+), #(0x[0-9a-f]+|\d+)$')


COUNT = {'maint_total': 0, 'maint_in_range': 0}


def main(path):
    pe = pefile.PE(path, fast_load=True)
    md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
    for sec in pe.sections:
        if not sec.Characteristics & 0x20000000:   # IMAGE_SCN_MEM_EXECUTE
            continue
        data = sec.get_data()
        va0 = BASE + sec.VirtualAddress
        off = 0
        while off + 4 <= len(data):
            pages = {}
            for (addr, size, mn, ops) in md.disasm_lite(data[off:], va0 + off):
                off = addr - va0 + size
                if mn in ('pacibsp', 'ret', 'retab'):
                    pages.clear()
                if mn == 'adrp':
                    r, imm = ops.split(', #')
                    pages[r] = int(imm, 16)
                    continue
                if mn == 'bl':
                    t = int(ops.lstrip('#'), 16)
                    if t in CALLS:
                        print(f'{addr:x} call {CALLS[t]} {mn} {ops}')
                if mn in ('dc', 'ic', 'sys', 'sysl') and DC_RANGE[0] <= addr < DC_RANGE[1]:
                    COUNT['maint_in_range'] += 1
                    print(f'{addr:x} cachemaint - {mn} {ops}')
                if mn in ('dc', 'ic', 'sys', 'sysl'):
                    COUNT['maint_total'] += 1
                m = MEM.match(ops)
                if m and m.group(1) in pages:
                    t = pages[m.group(1)] + int(m.group(2) or '0', 0)
                    if t in DATA:
                        print(f'{addr:x} data {DATA[t]} {mn} {ops}')
                m = ADD.match(ops)
                derived = None
                if mn == 'add' and m and m.group(2) in pages:
                    t = pages[m.group(2)] + int(m.group(3), 0)
                    derived = (m.group(1), t)
                    if t in DATA:
                        print(f'{addr:x} addr {DATA[t]} {mn} {ops}')
                    if t in CALLS:
                        print(f'{addr:x} fnptr {CALLS[t]} {mn} {ops}')
                # 这条指令覆盖了某个被跟踪的寄存器：作废它
                first = ops.split(',')[0].strip()
                if first in pages and not STORE_LIKE.match(mn):
                    del pages[first]
                if derived:                      # 'add xd, xn, #imm' 让 xd 里仍是绝对地址
                    pages[derived[0]] = derived[1]
            else:
                # disasm_lite 遇到无法译码的字就停：跳过一个字继续
                off += 4
                continue


if __name__ == '__main__':
    main(sys.argv[1])
    print(f"# DC/IC/SYS instructions in all exec sections: {COUNT['maint_total']}; "
          f"inside {DC_RANGE[0]:x}-{DC_RANGE[1]:x} (HalpGic3*/HalpIts*): {COUNT['maint_in_range']}")
