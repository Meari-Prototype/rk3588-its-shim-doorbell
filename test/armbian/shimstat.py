#!/usr/bin/env python3
"""打印 GIC ITS EL2 垫片的统计、事件日志和每个核的数据（状态布局 v3 至 v6）。

在垫片下启动的 Linux 上以 root 运行。垫片内存是预留的（不是 System RAM），
因此 /dev/mem 以不可缓存方式映射它；垫片在每次 ITS/GICR 访问或注入异常后
把统计和日志条目写回 DRAM。SMC/HVC 异常（PSCI，空闲时很频繁）只更新计数器、
不写回，因此要等下一次 ITS/GICR 访问后才看得到。

带 --prev 时改为打印上一次启动的副本：垫片安装时（或 panic 后被跳过时），若
DRAM 里还保留着上一次启动的状态（热复位），SEC 会先把它的统计和日志复制到
base + 0x30000。panic 后跳过垫片的那次启动在 base 处有标记 RKITSKIP；
这时 panic 的记录在副本里。

偏移取自 test/host/state-offsets.sh（固件编译器看到的布局）。

用法：python3 -I shimstat.py [--prev] [--all] [base]     （默认 base 0x08000000）
      --all 打印整个日志（256 条事件），而不是最后 64 条
"""
import mmap
import os
import struct
import sys

PREV = False
ALL = False
pos_args = []
for a in sys.argv[1:]:
    if a == "--prev":
        PREV = True
    elif a == "--all":
        ALL = True
    elif a in ("-h", "--help"):
        print(__doc__.strip())
        sys.exit(0)
    elif a.startswith("-"):
        sys.exit("ERROR: unknown option %r (usage: shimstat.py [--prev] [--all] [base])" % (a,))
    else:
        pos_args.append(a)
if len(pos_args) > 1:
    sys.exit("ERROR: too many arguments (usage: shimstat.py [--prev] [--all] [base])")

STATUS_NAMES = {0: "ItsShimInstall() did not run", 1: "active", 2: "disabled (ItsShimMode 0 or absent)",
                3: "skipped: the previous boot ended in a shim panic", 4: "invalid ItsShimMode",
                5: "SEC entered with the MMU on", 6: "SEC not entered at EL2", 7: "unexpected MPIDR_EL1",
                8: "shim code outside the firmware volume", 9: "DDR_MEM ATAG missing or not usable",
                10: "GIC not the expected GIC-600 configuration", 11: "EL2 translation tables did not fit",
                12: "an ITS or the LPIs were already enabled"}
EFIVARS_DIR = "/sys/firmware/efi/efivars"
STATUS_VAR = os.path.join(EFIVARS_DIR, "ItsShimStatus-10f41c33-a468-42cd-85ee-7043213f73a3")
if not os.path.ismount(EFIVARS_DIR) and not os.path.isdir(EFIVARS_DIR):
    print("ItsShimStatus (this boot): efivarfs not mounted at %s" % EFIVARS_DIR)
else:
    try:
        with open(STATUS_VAR, "rb") as f:
            raw = f.read()
        if len(raw) < 28:
            print("ItsShimStatus (this boot): variable truncated (%d bytes)" % len(raw))
        else:
            sv, st, sm, _, sd = struct.unpack_from("<IIIIQ", raw, 4)       # 开头 4 字节是属性
            print("ItsShimStatus (this boot): v%d status %d (%s), ItsShimMode %s, detail 0x%x" % (
                sv, st, STATUS_NAMES.get(st, "?"), "not read" if sm == 0xFFFFFFFF else "0x%02x" % sm, sd))
    except FileNotFoundError:
        if not os.path.ismount(EFIVARS_DIR):
            print("ItsShimStatus (this boot): efivarfs not mounted at %s" % EFIVARS_DIR)
        else:
            print("ItsShimStatus (this boot): variable absent (firmware without ItsShimStatus)")
    except OSError as e:
        print("ItsShimStatus (this boot): unreadable (%s)" % e)

BASE = int(pos_args[0], 0) if pos_args else 0x08000000
PREV_OFFSET = 0x30000
SIGNATURE = struct.unpack("<Q", b"RKITSHIM")[0]
SKIPPED = struct.unpack("<Q", b"RKITSKIP")[0]
STATS = ("Traps MmioReads MmioWrites Commands Mapd Smc Hvc Decoded Injected CpuEntries Panic PanicEsr "
         "PanicElr PanicFar PanicCpu LogHead MaxTrapTicks MaxTrapEsr CounterFreq Mode ReservedAccesses Refused").split()
# 取自 test/host/state-offsets.sh：状态布局 v4、v5、v6（含被拒绝访问的记录）
OFF4 = {"Log": 256, "BankCount": 8448, "Bank": 8456, "GicdIdBits": 8616, "Prop": 8624, "GictErrors": 8636,
        "GictAccessible": 8640, "Its": 8648, "Gicr": 9048, "Cpu": 9280, "Size": 9792}
OFF5 = {"Log": 256, "BankCount": 8448, "Bank": 8456, "GicdIdBits": 8616, "Prop": 8624, "GictErrors": 8636,
        "GictAccessible": 8640, "GictRecords": 8644, "DirectLpi": 8648, "FvProtected": 8652, "Its": 8656,
        "Gicr": 9072, "Cpu": 9280, "Size": 9792}
OFF6 = {"Log": 256, "Rejected": 8448, "BankCount": 9472, "Bank": 9480, "GicdIdBits": 9640, "Prop": 9648,
        "GictErrors": 9660, "GictAccessible": 9664, "GictRecords": 9668, "DirectLpi": 9672, "FvProtected": 9676,
        "Its": 9680, "Gicr": 10096, "Cpu": 10304, "Size": 10816}
OFF = OFF6
REJECTED_RECORDS = 32
MAX_BANKS = 10
ITS_CWRITER, ITS_STUCK, ITS_WAITCREADR, ITS_BASERPRESENT = 84, 180, 184, 200
CPU_SIZE, CPU_ENTRIES, CPU_ONPENDING, CPU_ONBE = 64, 48, 56, 60
STACK_OFFSET, STACK_SIZE, STACK_GUARD = 0x18000, 0x2000, 0x1000
ESTACK_OFFSET, ESTACK_SIZE = 0x2A000, 0x400
LOG_SIZE, LOG_PINNED = 256, 32
STACK_FILL = 0x5354414B5354414B
PANICS = {1: "EL2 synchronous exception", 2: "EL2 IRQ", 3: "EL2 FIQ", 4: "EL2 SError", 5: "SError from EL1",
          6: "exception from AArch32", 7: "IRQ from EL1 (HCR_EL2.IMO is 0)", 8: "FIQ from EL1",
          9: "test panic (HVC)", 10: "core entered through PSCI as another core", 11: "ITS stuck (watchdog)",
          12: "GIC table in firmware memory (ITT or level 2 page)", 13: "core resumed from a suspend without entry point",
          14: "core entered through the CPU_ON entry point with no CPU_ON in progress"}
LOG_TYPES = {
    1: ("ITS_CBASER", "its", "value", "-"),
    2: ("ITS_BASER", "its|n<<8", "value", "hw"),
    3: ("GICR_PROP", "cpu", "value", "size"),
    4: ("GICR_PEND", "cpu", "value", "size"),
    5: ("GICR_ENABLE", "cpu", "ctlr", "-"),
    6: ("MAPD", "its|dev<<8", "itt", "size"),
    7: ("CPU_ON", "cpu", "entry", "result"),
    8: ("INJECT", "esr_el2", "far", "elr"),
    11: ("ITS_STALL", "its", "creadr", "cwriter"),
    17: ("INSTALL", "gicr_typer", "actlr_el2", "gits_typer"),
    19: ("GICT_MISC1", "record", "misc1", "-"),
    20: ("ITS_STUCK_MEM", "dw0", "dw1", "dw2"),
    22: ("ITS_VALID", "its", "cbaser", "cleared"),
    23: ("PROTECT", "fv", "size", "-"),
}
REFUSED_KINDS = {0: "ITS register", 1: "GICR register", 2: "MAPD ITT", 3: "level 2 page"}
ITS_SYNDROMES = {0x10301: "INT_DEVICE_OOR", 0x10304: "INT_UNMAPPED_DEVICE", 0x10305: "INT_ID_OOR",
                 0x10307: "INT_UNMAPPED_INTERRUPT", 0x10310: "INT_ITE_INVALID", 0x10320: "INT_TGT_OOR",
                 0x10322: "INT_CHIP_OFFLINE_OOR", 0x10323: "INT_LPI_OFF", 0x10326: "INT_PHYSICALID_OOR"}
SW_SYNDROMES = {0x0: "SYN_ACE_BAD", 0x1: "SYN_PPI_PWRDWN", 0x2: "SYN_PPI_PWRCHANGE", 0x3: "SYN_GICR_ARE",
                0x4: "SYN_PROPBASE_ACC", 0x5: "SYN_PENDBASE_ACC", 0x6: "SYN_LPI_CLR", 0x7: "SYN_WAKER_CHANGE",
                0x8: "SYN_SLEEP_FAIL", 0x9: "SYN_PGE_ON_QUIESCE", 0xA: "SYN_GICD_CTLR"}


def gict_err(a0, st, a2):
    rec, addr, data = a0 & 0xFF, a0 >> 8, a2 & 0xFFFFFFFF
    ierr, serr = (st >> 8) & 0xFF, st & 0xFF
    if rec >= 13:
        what = "ITS%d %s" % (rec - 13, ITS_SYNDROMES.get(data & 0xFFFFFF, "syndrome 0x%x" % (data & 0xFFFFFF)))
    elif rec == 0:
        what = SW_SYNDROMES.get(ierr, "IERR 0x%x" % ierr)
    else:
        what = "IERR 0x%x" % ierr
    return "GICT rec%d %s: STATUS=0x%x (UE=%d OF=%d SERR=0x%x) ADDR=0x%x MISC0=0x%x" % (
        rec, what, st, (st >> 29) & 1, (st >> 27) & 1, serr, addr, a2)


def opsr(v):
    return "OPSR=0x%016x complete=%d pass=%d busy=%d target=%d pINTID=%d" % (
        v, v >> 63, (v >> 62) & 1, (v >> 61) & 1, (v >> 32) & 0x1FFF, v & 0xFFFF)


ITS_CMDS = {0x01: "MOVI", 0x03: "INT", 0x04: "CLEAR", 0x05: "SYNC", 0x08: "MAPD", 0x09: "MAPC",
            0x0A: "MAPTI", 0x0B: "MAPI", 0x0C: "INV", 0x0D: "INVALL", 0x0E: "MOVALL", 0x0F: "DISCARD"}


def its_cmd(its, d0, d1, d2):
    op = d0 & 0xFF
    name = ITS_CMDS.get(op, "cmd%02x" % op)
    dev, ev = d0 >> 32, d1 & 0xFFFFFFFF
    if op == 0x08:
        return "ITS%d %-7s dev=0x%x size=%d itt=0x%x V=%d" % (its, name, dev, (d1 & 0x1F) + 1, d2 & 0x000FFFFFFFFFFF00, d2 >> 63)
    if op == 0x09:
        return "ITS%d %-7s icid=%d rd=0x%x V=%d" % (its, name, d2 & 0xFFFF, (d2 >> 16) & 0xFFFFFFFFF, d2 >> 63)
    if op == 0x0A:
        return "ITS%d %-7s dev=0x%x event=%d lpi=%d icid=%d" % (its, name, dev, ev, d1 >> 32, d2 & 0xFFFF)
    if op in (0x0B, 0x01):
        return "ITS%d %-7s dev=0x%x event=%d icid=%d" % (its, name, dev, ev, d2 & 0xFFFF)
    if op in (0x03, 0x04, 0x0C, 0x0F):
        return "ITS%d %-7s dev=0x%x event=%d" % (its, name, dev, ev)
    if op == 0x0D:
        return "ITS%d %-7s icid=%d" % (its, name, d2 & 0xFFFF)
    return "ITS%d %-7s 0x%016x 0x%016x 0x%016x" % (its, name, d0, d1, d2)


def esr(v):
    return "ESR 0x%x (EC 0x%02x, ISS 0x%x)" % (v, (v >> 26) & 0x3F, v & 0x1FFFFFF)


def slot(seq):
    if version < 4:                       # 状态 v3：整个日志都是环形
        return seq % LOG_SIZE
    return seq if seq < LOG_PINNED else LOG_PINNED + (seq - LOG_PINNED) % (LOG_SIZE - LOG_PINNED)


try:
    fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
except OSError as e:
    sys.exit("can't open /dev/mem: %s" % e)
try:
    try:
        mem = mmap.mmap(fd, 0x40000, mmap.MAP_SHARED, mmap.PROT_READ, offset=BASE)
    except OSError as e:
        sys.exit("can't map 0x%x: %s (the memory is not reserved: no shim in this boot, and no record kept)" % (BASE, e))
finally:
    os.close(fd)
try:
    live_sig = struct.unpack_from("<Q", bytes(mem[0:64]), 0)[0]
    if live_sig == SKIPPED and not PREV:
        print("shim skipped for this boot: the previous boot ended in a shim panic; its record (--prev):")
        PREV = True
    offset = PREV_OFFSET if PREV else 0
    length = OFF6["BankCount"] if PREV else (OFF6["Size"] + 63) // 64 * 64   # 取较大的布局；按 64 的倍数：Device 内存，对齐复制
    data = bytes(mem[offset:offset + length])
    stacks = b"" if PREV else bytes(mem[STACK_OFFSET:STACK_OFFSET + 8 * STACK_SIZE])
    estacks = b"" if PREV else bytes(mem[ESTACK_OFFSET:ESTACK_OFFSET + 8 * ESTACK_SIZE])
finally:
    mem.close()

sig, version, size = struct.unpack_from("<QII", data, 0)
if sig != SIGNATURE:
    sys.exit("no shim signature at 0x%x (got 0x%016x)" % (BASE + offset, sig))
if version < 3:
    sys.exit("shim state v%d: use the shimstat.py of that shim version" % version)
if version < 5:
    OFF = OFF4
elif version < 6:
    OFF = OFF5
ITS_SIZE = 208 if version >= 5 else 200
print("%sshim state v%d, %d bytes, at 0x%x" % ("previous boot: " if PREV else "", version, size, BASE + offset))
v = dict(zip(STATS, struct.unpack_from("<%dQ" % len(STATS), data, 16)))
for name in STATS[:10]:
    print("  %-12s %d" % (name, v[name]))
freq = v["CounterFreq"] or 24000000
print("  %-12s %d ticks = %.1f us, %s" % ("MaxTrap", v["MaxTrapTicks"], v["MaxTrapTicks"] * 1e6 / freq, esr(v["MaxTrapEsr"])))
print("  %-12s 0x%x (ItsShimMode 0x%02x, extra 0x%x)" % ("Mode", v["Mode"], v["Mode"] & 0xFF, v["Mode"] >> 8))
if v["Panic"]:
    print("  PANIC        reason %d (%s), %s, ELR 0x%x, FAR 0x%x, MPIDR 0x%x" % (
        v["Panic"], PANICS.get(v["Panic"], "?"), esr(v["PanicEsr"]), v["PanicElr"], v["PanicFar"], v["PanicCpu"]))
else:
    print("  Panic        none")
if version >= 5:
    print("  %-12s %d (accesses to reserved offsets, absent registers or with a width the register lacks)" % (
        "Reserved", v["ReservedAccesses"]))
    print("  %-12s %d (GIC tables in firmware memory refused)" % ("Refused", v["Refused"]))
if version >= 6:
    # 这些访问中的前 REJECTED_RECORDS 次：寄存器、宽度、方向，以及指令地址（ELR_EL2）。
    names = ({0x000: "GITS_CTLR", 0x004: "GITS_IIDR", 0x008: "GITS_TYPER", 0x010: "GITS_MPAMIDR", 0x014: "GITS_PARTIDR",
              0x018: "GITS_MPIDR", 0x040: "GITS_STATUSR", 0x048: "GITS_UMSIR", 0x080: "GITS_CBASER",
              0x088: "GITS_CWRITER", 0x090: "GITS_CREADR"},
             {0x000: "GICR_CTLR", 0x004: "GICR_IIDR", 0x008: "GICR_TYPER", 0x010: "GICR_STATUSR", 0x014: "GICR_WAKER",
              0x018: "GICR_MPAMIDR", 0x01C: "GICR_PARTIDR", 0x040: "GICR_SETLPIR", 0x048: "GICR_CLRLPIR",
              0x070: "GICR_PROPBASER", 0x078: "GICR_PENDBASER", 0x0A0: "GICR_INVLPIR", 0x0B0: "GICR_INVALLR",
              0x0C0: "GICR_SYNCR"})
    for n in range(8):
        names[0][0x100 + 8 * n] = "GITS_BASER%d" % n
    for r in range(min(v["ReservedAccesses"], REJECTED_RECORDS)):
        kind, a0, a1, a2 = struct.unpack_from("<4Q", data, OFF["Rejected"] + r * 32)
        if kind != 25:
            print("    rejected %2d: (record not written)" % r)
            continue
        k, idx, off, sz, wr = a0 & 0xFF, (a0 >> 8) & 0xFF, (a0 >> 16) & 0xFFFF, (a0 >> 32) & 0xFF, (a0 >> 40) & 1
        reg = names[k & 1].get(off) or (names[k & 1].get(off & ~7, "") + ("+4" if off & 4 else ""))
        print("    rejected %2d: %s%d +0x%03x %-16s %s %d bytes%s ELR 0x%x" % (
            r, ("ITS", "GICR")[k & 1], idx, off, reg or "-", ("read ", "write")[wr], sz,
            (" value 0x%x" % a1) if wr else "", a2))

if not PREV:
    banks = struct.unpack_from("<Q", data, OFF["BankCount"])[0]
    if banks > MAX_BANKS or OFF["Bank"] + 16 * banks > OFF["GicdIdBits"]:
        sys.exit("ERROR: corrupt BankCount %d (max %d)" % (banks, MAX_BANKS))
    print("  DRAM banks   " + ", ".join("0x%x-0x%x" % struct.unpack_from("<2Q", data, OFF["Bank"] + 16 * i) for i in range(banks)))
    prop = struct.unpack_from("<Q", data, OFF["Prop"])[0]
    print("  LPI props    base 0x%x IdBits %d; GicdIdBits %d; GICT errors logged %d, GICT accessible %d" % (
        prop & ~0xFFF, prop & 0xFF, struct.unpack_from("<I", data, OFF["GicdIdBits"])[0],
        struct.unpack_from("<I", data, OFF["GictErrors"])[0], struct.unpack_from("<I", data, OFF["GictAccessible"])[0]))
    if version >= 5:
        print("  GIC          GICT records %d, DirectLPI %d, firmware volume protected %d" % tuple(
            struct.unpack_from("<I", data, OFF[n])[0] for n in ("GictRecords", "DirectLpi", "FvProtected")))
    for i in range(2):
        o = OFF["Its"] + i * ITS_SIZE
        base, cbaser = struct.unpack_from("<2Q", data, o)
        print("  ITS%d         base 0x%x CBASER 0x%x CWRITER 0x%x stuck-logged %d waiting-at 0x%x%s" % (
            i, base, cbaser, struct.unpack_from("<I", data, o + ITS_CWRITER)[0],
            struct.unpack_from("<I", data, o + ITS_STUCK)[0], struct.unpack_from("<Q", data, o + ITS_WAITCREADR)[0],
            (" BASERs present 0x%x" % struct.unpack_from("<I", data, o + ITS_BASERPRESENT)[0]) if version >= 5 else ""))
    for c in range(8):
        o = OFF["Cpu"] + c * CPU_SIZE
        words = struct.unpack_from("<%dQ" % (STACK_SIZE // 8), stacks, c * STACK_SIZE)
        guard = words[:STACK_GUARD // 8]
        stack = words[STACK_GUARD // 8:]
        untouched = 0
        while untouched < len(stack) and stack[untouched] == STACK_FILL:
            untouched += 1
        ew = struct.unpack_from("<%dQ" % (ESTACK_SIZE // 8), estacks, c * ESTACK_SIZE)
        eu = 0
        while eu < len(ew) and ew[eu] == STACK_FILL:
            eu += 1
        print("  core %d       entries %d on-pending %d; stack used %d of %d bytes, guard page %s; exception stack used %d of %d" % (
            c, struct.unpack_from("<Q", data, o + CPU_ENTRIES)[0], struct.unpack_from("<I", data, o + CPU_ONPENDING)[0],
            (len(stack) - untouched) * 8, len(stack) * 8,
            "intact" if all(w == STACK_FILL for w in guard) else "WRITTEN", (len(ew) - eu) * 8, ESTACK_SIZE))

head = v["LogHead"]
if head > 100_000_000:
    print("WARNING: LogHead %d looks suspiciously large; showing last %d slots only" % (head, LOG_SIZE))
    head = LOG_SIZE
# 事件 0..31 固定占位；之后的在其余 224 个位置里循环，因此其中最老的会丢失。
pinned = LOG_PINNED if version >= 4 else 0
ring = LOG_SIZE - pinned
shown = list(range(min(head, pinned))) + list(range(max(pinned, head - ring), head))
if not ALL:
    shown = shown[-64:]
print("log: %d events, showing %d%s" % (head, len(shown),
      " (events %d-%d lost)" % (pinned, head - ring - 1) if ALL and head - ring > pinned else ""))
for seq in shown:
    kind, a0, a1, a2 = struct.unpack_from("<4Q", data, 256 + slot(seq) * 32)
    if kind in (9, 10):
        print("  %4d %s" % (seq, its_cmd(kind - 9, a0, a1, a2)))
        continue
    if kind == 12:
        print("  %4d %s" % (seq, gict_err(a0, a1, a2)))
        continue
    if kind == 16:
        print("  %4d ITS_HANDOVER ITS%d GITS_CTLR=0x%x CWRITER=0x%x CREADR=0x%x%s" % (
            seq, a0 & 0xFF, (a0 >> 8) & 0xFFFFFFFF, a1, a2, " (CWRITER cleared)" if a0 >> 63 else ""))
        continue
    if kind == 18:
        creadr = (a0 >> 8) & 0xFFFFF
        print("  %4d ITS_STUCK   ITS%d CREADR=0x%x (Stalled=%d) GITS_CTLR=0x%x (Quiescent=%d) CWRITER=0x%x cmd DW0=0x%016x (%s)" % (
            seq, a0 & 0xFF, creadr & ~0x1F, creadr & 1, a0 >> 32, (a0 >> 63) & 1, a1, a2,
            ITS_CMDS.get(a2 & 0xFF, "cmd%02x" % (a2 & 0xFF))))
        continue
    if kind == 26 or (kind == 21 and version < 5):    # 重试记录：状态 v4 使用事件号 21，v5 及之后使用 26
        print("  %4d ITS_RETRY   ITS%d CREADR before 0x%x (Stalled=%d) -> after 0x%x (Stalled=%d), GITS_CTLR=0x%x" % (
            seq, a0 & 0xFF, (a0 >> 8) & ~0x1F & 0xFFFFF, (a0 >> 8) & 1, a1 & 0xFFFE0, a1 & 1, a2))
        continue
    if kind == 21:
        print("  %4d ITS_CATCHUP ITS%d commands 0x%x-0x%x handled as the OS enabled the ITS" % (seq, a0, a1, a2))
        continue
    if kind == 24:
        k = a0 & 0xFF
        print("  %4d REFUSED     %s %d detail 0x%x: table 0x%x size 0x%x in firmware memory" % (
            seq, REFUSED_KINDS.get(k, "kind %d" % k), (a0 >> 8) & 0xFF, a0 >> 16, a1, a2))
        continue
    if kind in (13, 14, 15):
        name = {13: "TRIAL", 14: "TRACK_ARMED", 15: "TRACK_HIT"}[kind]
        print("  %4d %-11s ITS%d dev=0x%x event=%d %s" % (seq, name, a0 & 0xFF, a0 >> 8, a1, opsr(a2)))
        continue
    name, n0, n1, n2 = LOG_TYPES.get(kind, ("type%d" % kind, "a0", "a1", "a2"))
    print("  %4d %-11s %s=0x%x %s=0x%x %s=0x%x" % (seq, name, n0, a0, n1, a1, n2, a2))
