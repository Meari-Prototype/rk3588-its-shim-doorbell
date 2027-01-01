#!/usr/bin/env python3
# decode-test/run.py：rk3588-its-shim-doorbell。以 GNU objdump 作为独立译码器核对 ItsShimDecode()。
# 为宿主机编译 harness.c + ItsShimDecode.c，生成指令字（译码器会遇到的每一类 load/store 编码：成对、无符号偏移、
# imm9 各形式、寄存器偏移，覆盖 V、opc、size、mode 和各寄存器，外加整个 load/store 空间里的随机字），用 objdump
# 反汇编，从 objdump 的文本推出期望的译码结果，逐字段比较。在 WSL 里运行：python3 -I run.py <固件树> [个数]
import os, random, re, subprocess, sys, tempfile
if len(sys.argv) < 2:
    sys.exit("usage: python3 -I run.py <edk2-rk3588-tree> [count]")
tree, count = sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 200000
src = os.path.join(tree, 'edk2-rockchip/Silicon/Rockchip/RK3588/Library/ItsShimLib')
here = os.path.dirname(os.path.abspath(__file__))
with tempfile.TemporaryDirectory(prefix='decode-test.') as work:
    exe = os.path.join(work, 'harness')
    subprocess.run(['gcc', '-O2', '-Wall', '-Werror', '-I', here, '-I', src, '-o', exe,
                    os.path.join(here, 'harness.c'), os.path.join(src, 'ItsShimDecode.c')], check=True)
    rng = random.Random(1)
    words = set()
    def rnd():
        return rng.getrandbits(32)
    # 决定形式的各字段的每种组合，寄存器和偏移随机。
    for _ in range(count // 4):
        w = rnd()
        words.add((w & ~0x3A000000) | 0x28000000)                  # load/store 成对（opc、V、mode、L 任意）
        words.add((w & ~0x3B000000) | 0x39000000)                  # 无符号立即数偏移
        words.add((w & ~0x3B200000) | 0x38000000)                  # imm9：不缩放、后变址、非特权、前变址
        words.add((w & ~0x3B200C00) | 0x38200800)                  # 寄存器偏移
    for _ in range(count // 4):
        words.add((rnd() & ~0x0A000000) | 0x08000000)              # load/store 空间里的任意位置（op0 = x1x0）
    # 边界值：Rn/Rt = 31，Rt == Rn，Rt == Rt2，极端偏移。
    for base in (0x28000000, 0x29000000, 0x29800000, 0x28800000, 0x39000000, 0x38000000, 0x38000400, 0x38000C00, 0x38200800):
        for sz in range(4):
            for opc in range(4):
                for regs in ((31, 31, 31), (1, 1, 1), (1, 2, 1), (2, 1, 1), (31, 0, 0), (0, 31, 0)):
                    rn, rt, rt2 = regs
                    for imm in (0, 0x40, 0x3F, 0x7F, 0x100, 0x1FF, 0xFFF):
                        w = base | (sz << 30) | (opc << 22) | (rn << 5) | rt
                        if base & 0x38000000 == 0x28000000:
                            w = (base & ~0xC0C00000) | (sz << 30) | ((opc & 1) << 22) | ((imm & 0x7F) << 15) | (rt2 << 10) | (rn << 5) | rt
                        elif base == 0x39000000:
                            w |= (imm & 0xFFF) << 10
                        elif base == 0x38200800:
                            w |= ((imm & 31) << 16) | (((imm >> 5) & 7) << 13) | (((imm >> 8) & 1) << 12)
                        else:
                            w |= (imm & 0x1FF) << 12
                        words.add(w)
    words = sorted(words)

    # objdump 2.42 遇到某些 SIMD&FP 编码会中止（get_sreg_qualifier_from_value 里的断言）：分块反汇编，
    # 中止的块一直拆到单个字为止，那个字不参与比较，只计数。
    text, crashed = {}, []
    def disassemble(lo, hi):
        binf = os.path.join(work, 'chunk.bin')
        with open(binf, 'wb') as f:
            for w in words[lo:hi]:
                f.write(w.to_bytes(4, 'little'))
        r = subprocess.run(['aarch64-linux-gnu-objdump', '-D', '-b', 'binary', '-m', 'aarch64', '--no-show-raw-insn', binf],
                           capture_output=True, text=True)
        if r.returncode != 0:
            if hi - lo == 1:
                crashed.append(words[lo])
                return
            mid = (lo + hi) // 2
            disassemble(lo, mid)
            disassemble(mid, hi)
            return
        for line in r.stdout.splitlines():
            m = re.match(r'^\s*([0-9a-f]+):\s+(.*)$', line)
            if m:
                text[lo + int(m.group(1), 16) // 4] = m.group(2).split('//')[0].strip()
    for lo in range(0, len(words), 8192):
        disassemble(lo, min(lo + 8192, len(words)))
    got = subprocess.run([exe], input=''.join(f'{w:08x}\n' for w in words), capture_output=True, text=True, check=True).stdout.split('\n')

SIZE = {'b': 1, 'h': 2, 'sw': 4}
def reg(r):
    if r in ('wzr', 'xzr'):
        return 31, r[0]
    if r in ('sp', 'wsp'):
        return 31, 'sp'
    m = re.fullmatch(r'([wx])(\d+)', r)
    return (int(m.group(2)), m.group(1)) if m else (None, None)
def num(s):
    return int(s.replace('#', ''), 0)

def expect(t):
    """期望的译码结果（元组），拒绝时为 None。"""
    m = re.fullmatch(r'(\S+)\s+(.*)', t)
    if not m:
        return None
    op, args = m.group(1), m.group(2)
    pair = op in ('ldp', 'stp', 'ldpsw', 'ldnp', 'stnp')
    single = re.fullmatch(r'(ld|st)(u?)r(s?)(b|h|w)?', op)
    if not pair and not single:
        return None                                    # PRFM、LDTR/STTR、只有 SIMD 的助记符、原子指令等
    mm = re.fullmatch(r'(\w+), (?:(\w+), )?\[(\w+)(.*)', args)
    if not mm:
        return None
    rt, rtk = reg(mm.group(1))
    rt2, rt2k = reg(mm.group(2)) if mm.group(2) else (0, None)
    rn, rnk = reg(mm.group(3))
    if rt is None or rtk == 'sp' or (mm.group(2) and (rt2 is None or rt2k == 'sp')) or rnk not in ('x', 'sp'):
        return None                                    # SIMD&FP 传送寄存器
    rest = mm.group(4)
    addr, imm, regoff, rm, option, shift = 0, 0, 0, 0, 0, 0
    if rest == ']':
        pass
    elif re.fullmatch(r', #(-?(0x)?[0-9a-f]+)\]', rest):
        imm = num(rest[2:-1])
    elif re.fullmatch(r', #(-?(0x)?[0-9a-f]+)\]!', rest):
        addr, imm = 1, num(rest[2:-2])
    elif re.fullmatch(r'\], #(-?(0x)?[0-9a-f]+)', rest):
        addr, imm = 2, num(rest[3:])
    else:
        r = re.fullmatch(r', (\w+)(?:, (lsl|uxtw|sxtw|sxtx)(?: #(\d+))?)?\]', rest)
        if not r:
            return None
        rm, rmk = reg(r.group(1))
        ext = r.group(2) or ('lsl' if rmk == 'x' else None)
        option = {'uxtw': 2, 'lsl': 3, 'sxtw': 6, 'sxtx': 7}[ext]
        shift = int(r.group(3) or 0)
        regoff = 1
    if pair:
        load = op.startswith('ld')
        size = 4 if op == 'ldpsw' or rtk == 'w' else 8
        extend = 1 if op == 'ldpsw' else 0
        if load and rt == rt2:
            return None
        if addr and rn != 31 and rn in (rt, rt2):
            return None
        return (1, int(load), size, extend, rt, rt2, rn, addr, 0, 0, 0, 0, imm)
    ld, unscaled, signed, suffix = single.groups()
    load = ld == 'ld'
    if suffix in ('b', 'h'):
        size = SIZE[suffix]
    elif suffix == 'w':
        size = 4
    else:
        size = 4 if rtk == 'w' else 8
    extend = 0
    if signed:
        extend = 1 if (suffix == 'w' or rtk == 'x') else 2
    if addr and rn != 31 and rn == rt:
        return None
    return (0, int(load), size, extend, rt, 0, rn, addr, regoff, rm, option, shift, imm)

bad, accepted, rejected = 0, 0, 0
crashset = set(crashed)
for i, w in enumerate(words):
    g = got[i].split()
    act = None if g[1] == '0' else tuple(int(x) for x in g[2:])
    if w in crashset:
        if act is not None:                            # 不参与比较，但译码器仍必须全部拒绝
            bad += 1
            print(f'MISMATCH {w:08x}: objdump aborts on it, decoder accepted {act}')
        continue
    exp = expect(text.get(i, ''))
    if exp != act:
        bad += 1
        if bad <= 25:
            print(f'MISMATCH {w:08x} "{text.get(i)}": expected {exp}, decoder {act}')
    elif act is None:
        rejected += 1
    else:
        accepted += 1
print(f'{len(words)} words: {accepted} decoded and equal, {rejected} rejected by both, {bad} mismatches; '
      f'{len(crashed)} left out because objdump aborts on them (all SIMD&FP: {all(w & (1 << 26) for w in crashed)})')
sys.exit(1 if bad else 0)
