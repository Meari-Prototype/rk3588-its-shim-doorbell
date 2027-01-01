// msiprobe.c：RK3588 上验证 PCIe 设备的 MSI 写入能落到哪些地址（Armbian，root 运行）。
// 用法：
//   msiprobe gic                 只读 GICD 的 ISPENDR13～15、ISENABLER13～15、ICFGR28～31
//   msiprobe r32|r64 <物理地址>       经 /dev/mem 读 32/64 位（只放行 read_ok() 里的地址；GIC 寄存器按其宽度访问，
//                                见 width_ok()）
//   msiprobe w32|w64 <物理地址> <值>  经 /dev/mem 写 32/64 位（只放行 write_ok() 里的地址与取值，宽度规则同上）；
//                                门铃字仅放行 32 位写，写前先确认门铃块由固件预留（db_reserved()）且 MCU 在转发
//   msiprobe sram7 read OPEN-TFA         读 SYSTEM_SRAM 安全区 7 的测试字 0xFF0FF040（run-reach-sram7.sh 专用）
//   msiprobe sram7 write <值> OPEN-TFA   写该字；确认字 OPEN-TFA 表示调用方已确认现有固件使用 open TF-A
//   msiprobe opr <its> <type> <dev> <ev>  写 GITS_OPR（0=Track 1=Trial 4=Track abort）并读回 OPSR
//   msiprobe cma <MiB> <秒>      从 /dev/dma_heap/reserved（CMA，4GB 以下）分一块，按 debugfs 的 CMA 位图前后之差算出物理
//                                地址并打印（PHYS <起点> <长度>），填 0x5a5a5a5a，盯住起点 +1MiB 那一页，结束前整块再扫一遍
//   msiprobe dram <秒> [low [--max-mib N] [--reserve-mib N]]
//                                申请并锁定一页内存（给 low 时分批扫描并挑一页物理地址低于 4GB 且不在 CMA 内的，命中后立即释放
//                                其余临时缓冲、仅锁定命中页），填 0x5a5a5a5a，清缓存，打印物理地址，然后在给定秒数内反复（先 dc civac
//                                再读）检查这一页，打印被改动的双字；结束前再核一次物理页没变
//   msiprobe fwd <INTID> [--max-mib N] [--reserve-mib N]
//                                用 CPU 代替 MCU 做门铃转发（链路验证，无需新固件）：像 dram low 一样分批扫描并锁定一页 4GB 以下
//                                非 CMA 内存（命中后立即释放其余临时缓冲，并按 /proc/meminfo 的 MemAvailable 保留安全余量避免 OOM；
//                                亦可通过环境变量 MSIPROBE_LOW_MAX_MIB / MSIPROBE_LOW_RESERVE_MIB 调整），打印 PHYS 与门铃字的地址
//                                （页 + 0x40），然后轮询门铃字：
//                                读到非 0 → 写 0 → 清缓存 → 读回 → 写 GICD_SETSPI_NSR，
//                                读 GICD_ISPENDR 看挂起位，再写 GICD_CLRSPI_NSR 与 GICD_ICPENDR 撤掉。INTID 只能是保留 SPI。
//                                忽略 SIGINT/SIGTERM/SIGHUP/SIGQUIT；仅当标准输入读到一行 quit 时打印 RESULT、退出并解锁该页。
//                                调用方须先把设备的 MSI 改回原值并读回确认，再发 quit。标准输入读到 EOF（调用方已不在）
//                                时继续持有该页并输出 WARNING 行。每 20 ms 核对一次物理页，变化时输出 PAGE-MOVED 行。
//                                WARNING 与 PAGE-MOVED 行同时写入 /dev/kmsg（调用方不在时，只有内核日志里看得到）
//   msiprobe dbstat              读固件预留的门铃块（0x07FC0000）的状态页，隔 1 秒再读一次心跳；
//                                签名为 MSDB 且心跳增长时退出码为 0（RUNNING），否则为 3（NOT-RUNNING）
//   msiprobe dbring <槽>         先确认门铃块由固件预留（db_reserved()），且签名为 MSDB、心跳在 200 ms 内增长（否则不写、
//                                退出码 3），再由 CPU 写槽的门铃字（值为该槽的 INTID），等 MCU 把它写回 0，读挂起位后撤掉；
//                                PASS 退出码 0，FAIL 退出码 3，拒绝执行为 2
//   msiprobe msiwin [选项] <地址低> <地址高> <数据> -- <命令>...
//                                在一个进程中改设备的 MSI、运行触发命令、恢复并读回（门铃脚本专用，见 msiwin.c）
//   msiprobe                     向标准错误输出用法并以 2 退出（参数不合时同样如此）。用法的最后一行为
//                                "msiwin protocol <协议号>"（msiwin.c 的 MW_PROTOCOL），门铃脚本在任何改动之前核对
// 设备侧的写入：改 MSI 地址/数据、再让设备发中断。门铃脚本经 msiwin，其余脚本经 lab-common.sh 或自己的 setpci。
// 保留 SPI（门铃用）：INTID 456～511，468 除外（HDMI 输入在用）。这些 SPI 在 Linux 下没有驱动，挂起也不会被送出。
// 编译（交叉编译，静态链接；须与 msiwin.c 位于同目录）：aarch64-linux-gnu-gcc -O2 -static -Wall -Wextra -o msiprobe msiprobe.c
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <linux/dma-heap.h>
#include <linux/dma-buf.h>

#define GICD_BASE 0xFE600000UL

// 门铃块（与固件 Include/MsiDoorbell.h 一致）：第 0 页是 MCU 写的状态，槽 i 是第 i+1 页，门铃字在页内 0x40。
#define DB_BLOCK      0x07FC0000UL
#define DB_SIZE       0x40000UL
#define DB_FIRST      456u
#define DB_SLOTS      56u
#define DB_SKIP       468u
#define DB_DOORBELL(slot) (DB_BLOCK + 0x1000UL * ((slot) + 1) + 0x40)

static int spi_ok(unsigned intid)   // 门铃可用的保留 SPI
{
    return intid >= DB_FIRST && intid < DB_FIRST + DB_SLOTS && intid != DB_SKIP;
}

static volatile uint32_t *map_phys(unsigned long pa, size_t len, int prot)
{
    int fd = open("/dev/mem", (prot & PROT_WRITE ? O_RDWR : O_RDONLY) | O_SYNC);
    if (fd < 0) { perror("open /dev/mem"); exit(2); }
    unsigned long base = pa & ~0xFFFUL;
    void *p = mmap(NULL, len + (pa - base), prot, MAP_SHARED, fd, (off_t)base);
    if (p == MAP_FAILED) { perror("mmap /dev/mem"); close(fd); exit(2); }
    close(fd);
    return (volatile uint32_t *)((char *)p + (pa - base));
}

static int cmd_gic(void)
{
    volatile uint32_t *g = map_phys(GICD_BASE, 0x1000, PROT_READ);
    for (int n = 13; n <= 15; n++)
        printf("ISPENDR%d %08" PRIx32 " ISENABLER%d %08" PRIx32 "\n", n, g[(0x200 + 4 * n) / 4], n, g[(0x100 + 4 * n) / 4]);
    for (int n = 28; n <= 31; n++)
        printf("ICFGR%d %08" PRIx32 "\n", n, g[(0xC00 + 4 * n) / 4]);
    return 0;
}

// 读写放行表：只放行本次研究用到的寄存器，防止手误写到别处（地址都是物理地址）。
#define SEG2_DBI 0xA40800000UL
#define SEG4_BAR 0xF4200000UL   // 0004:41:00.0 RTL8125（承载 ssh）的 MMIO BAR
static int read_ok(unsigned long pa)
{
    return (pa >= 0xFE600000UL && pa < 0xFE610000UL) ||               // GICD（不含 GICA 页）
           (pa >= 0xFE690000UL && pa < 0xFE691000UL) ||               // GICR CPU0 SGI 帧
           (pa >= 0xFE640000UL && pa < 0xFE641000UL) ||               // ITS0 控制帧
           (pa >= 0xFE660000UL && pa < 0xFE661000UL) ||               // ITS1 控制帧
           (pa >= 0xFD5B0000UL && pa < 0xFD5B0100UL) ||               // PHP_GRF
           (pa >= SEG2_DBI + 0x820 && pa < SEG2_DBI + 0x890) ||       // 段 2 DWC iMSI
           pa == SEG2_DBI + 0x8BC ||                                  // 段 2 MISC_CONTROL_1
           (pa >= 0xFE170000UL && pa < 0xFE170300UL) ||               // 段 2 CLIENT
           pa == 0xFEB5001CUL ||                                      // UART2 SCR
           (pa >= 0xFF0EF000UL && pa < 0xFF0EF100UL) ||               // 系统 SRAM（rkvdec 预留区末尾）
           pa == 0xF3200008UL || pa == 0xF320000CUL ||                // 段 3 RTL8125 MAR0/MAR4
           pa == SEG4_BAR + 0x38 || pa == SEG4_BAR + 0x3C ||          // 段 4 RTL8125 IntrMask/IntrStatus
           pa == 0xA40C00820UL || pa == 0xA40C00828UL ||              // 段 3 DWC iMSI ADDR_LO / g0 EN（未用）
           pa == 0xA40000820UL || pa == 0xA40000828UL ||              // 段 0 DWC iMSI ADDR_LO / g0 EN（未用）
           (pa >= DB_BLOCK && pa < DB_BLOCK + DB_SIZE);               // 门铃块（固件预留时）
}
static int write_ok(unsigned long pa, uint64_t v)
{
    if (pa == 0xFD5B0028UL)   // PHP_GRF_ITS_TADDR0：只放行复位值、GICA 页、ITS1 页和 CMA 区（0xCBE00000-0xDBDFFFFF）里的页
        return v == 0x0fe65 || v == 0x0fe61 || v == 0x0fe67 || (v >= 0x0cbe0 && v < 0x0dbe0);
    if (pa == SEG2_DBI + 0x8BC)                      // MISC_CONTROL_1：只放行原值与置 DBI_RO_WR_EN
        return v == 0x000bff40 || v == 0x000bff41;
    if (pa == 0xFE600120UL || pa == 0xFE6001A0UL)   // GICD_ISENABLER8/ICENABLER8：只放行段 2 的 legacy(272)/sys(275) 两位
        return v == 0x00090000;
    if (pa == GICD_BASE + 0x280 + 4 * 14 || pa == GICD_BASE + 0x280 + 4 * 15) {   // GICD_ICPENDR14/15：只放行单个保留 SPI 的位
        unsigned n = (unsigned)((pa - GICD_BASE - 0x280) / 4);
        for (unsigned b = 0; b < 32; b++)
            if (v == (1ULL << b)) return spi_ok(n * 32 + b);
        return 0;
    }
    if (pa >= DB_BLOCK && pa < DB_BLOCK + DB_SIZE) {   // 门铃块：仅放行门铃字，值为该槽的 INTID
        unsigned long off = pa - DB_BLOCK;
        unsigned slot = (unsigned)(off / 0x1000) - 1;
        return off >= 0x1000 && (off & 0xFFF) == 0x40 && slot < DB_SLOTS && v == DB_FIRST + slot && spi_ok(DB_FIRST + slot);
    }
    if (pa == 0xFE600040UL || pa == 0xFE600048UL ||   // GICD_SETSPI_NSR/CLRSPI_NSR 与 GICA 的同名寄存器：
        pa == 0xFE610040UL || pa == 0xFE610048UL)     // 只放行保留 SPI 的 INTID
        return v <= 0xFFFFFFFFULL && spi_ok((unsigned)v);
    return pa == 0xFE6005C8UL ||                                      // GICD_IPRIORITYR（INTID 456-459，未用）
           pa == 0xFE690410UL ||                                      // GICR_IPRIORITYR4（CPU0 PPI 16-19，未用）
           pa == 0xFE640028UL || pa == 0xFE660028UL ||                // GITS_OPR（Track/Trial）
           pa == 0xFEB5001CUL || pa == 0xFF0EF040UL ||
           pa == 0xF3200008UL || pa == 0xF320000CUL ||
           (pa >= SEG2_DBI + 0x820 && pa < SEG2_DBI + 0x888 && (pa & 3) == 0) ||
           pa == SEG4_BAR + 0x38 || pa == 0xA40C00820UL || pa == 0xA40C00828UL ||
           pa == 0xA40000820UL || pa == 0xA40000828UL;
}

// GIC-600 仅接受 programmers model 所列宽度的单拍访问，其余访问被拒绝（GIC-600 TRM r1p6 2.1）。
// 放行范围内的 64 位寄存器：ITS 控制帧的 GITS_TYPER、GITS_OPR、GITS_OPSR、GITS_CBASER、GITS_CWRITER、
// GITS_CREADR、GITS_BASER0/1（GIC-600 TRM r1p6 Table 4-35），以及 GICD_IROUTER<n>（GICD + 0x6100～0x7FD8）；
// GICR 的 SGI 帧无 64 位寄存器。64 位寄存器仅放行对齐的 64 位访问：GIC 架构规范仅在有 PE 支持 AArch32 时
// 才要求支持对其两半的 32 位访问（IHI 0069G 12.1.3），本机 GIC-600 是否接受未确认。
// 其余 GIC 寄存器仅放行对齐的 32 位访问。
static int gic_reg64(unsigned long pa)
{
    unsigned long frame = pa & ~0xFFFFUL, off = pa & 0xFFFFUL;
    if (frame == 0xFE640000UL || frame == 0xFE660000UL)
        return off == 0x08 || off == 0x28 || off == 0x30 || off == 0x80 || off == 0x88 || off == 0x90 ||
               off == 0x100 || off == 0x108;
    return pa >= 0xFE606100UL && pa <= 0xFE607FD8UL;
}
static int width_ok(unsigned long pa, int width)
{
    if (pa < 0xFE600000UL || pa >= 0xFE700000UL) return 1;
    if (pa & (unsigned long)(width / 8 - 1)) return 0;
    return width == (gic_reg64(pa & ~7UL) ? 64 : 32);
}

static int db_running(volatile uint32_t *st);
static int db_reserved(char *why, size_t len);

static int cmd_w(unsigned long pa, uint64_t v, int width)
{
    if (!write_ok(pa, v)) { fprintf(stderr, "refused: write %#" PRIx64 " to %#lx\n", v, pa); return 2; }
    if (!width_ok(pa, width)) { fprintf(stderr, "refused: %d-bit access to GIC register %#lx\n", width, pa); return 2; }
    if (pa >= DB_BLOCK && pa < DB_BLOCK + DB_SIZE) {   // 门铃字：仅放行 32 位写；块须由固件预留，且 MCU 在转发
        char why[160];
        if (width != 32) { fprintf(stderr, "refused: %d-bit write to doorbell %#lx (32-bit only)\n", width, pa); return 2; }
        if (!db_reserved(why, sizeof why)) { fprintf(stderr, "refused: doorbell block not reserved (%s)\n", why); return 2; }
        if (!db_running(map_phys(DB_BLOCK, 0x1000, PROT_READ))) { fprintf(stderr, "refused: MCU not forwarding\n"); return 3; }
    }
    volatile void *r = map_phys(pa, 8, PROT_READ | PROT_WRITE);
    if (width == 64) *(volatile uint64_t *)r = v; else *(volatile uint32_t *)r = (uint32_t)v;
    __asm__ volatile("dsb sy" ::: "memory");
    printf("wrote %#" PRIx64 " to %#lx\n", v, pa);
    return 0;
}

static int cmd_r(unsigned long pa, int width)
{
    if (!read_ok(pa)) { fprintf(stderr, "refused: read of %#lx not allowed\n", pa); return 2; }
    if (!width_ok(pa, width)) { fprintf(stderr, "refused: %d-bit access to GIC register %#lx\n", width, pa); return 2; }
    volatile void *r = map_phys(pa, 8, PROT_READ);
    if (width == 64) printf("%#lx = %016" PRIx64 "\n", pa, *(volatile uint64_t *)r);
    else printf("%#lx = %08" PRIx32 "\n", pa, *(volatile uint32_t *)r);
    return 0;
}

// GITS_OPR：type 0=Track 1=Trial 4=Track abort；写后读回 OPR，再按需轮询 OPSR。
static int cmd_opr(int its, int type, unsigned dev, unsigned ev)
{
    unsigned long b = its ? 0xFE660000UL : 0xFE640000UL;
    uint64_t v = ((uint64_t)type << 60) | ((uint64_t)dev << 32) | ev;
    if (cmd_w(b + 0x28, v, 64)) return 2;
    volatile uint64_t *opr = (volatile uint64_t *)map_phys(b + 0x28, 8, PROT_READ);
    volatile uint64_t *opsr = (volatile uint64_t *)map_phys(b + 0x30, 8, PROT_READ);
    printf("OPR readback %016" PRIx64 "\n", *opr);
    if (type == 1) for (int i = 0; i < 1000 && ((*opsr >> 61) & 1); i++) usleep(100);
    uint64_t s = *opsr;
    printf("OPSR %016" PRIx64 " complete=%d pass=%d in_progress=%d locked=%d target=%u pid=%u\n", s,
           (int)(s >> 63), (int)((s >> 62) & 1), (int)((s >> 61) & 1), (int)((s >> 48) & 1),
           (unsigned)((s >> 32) & 0x1fff), (unsigned)(s & 0xffff));
    return 0;
}

// 由 /proc/self/pagemap 查虚拟地址的物理地址；失败返回 -1，不退出（fwd 持有锁定页时不能因此退出）。
// 页帧号读作 0 也算失败：没有 CAP_SYS_ADMIN 时内核把页帧号报告为 0。
static int page_phys(void *v, uint64_t *pa)
{
    int fd = open("/proc/self/pagemap", O_RDONLY);
    if (fd < 0) return -1;
    uint64_t e = 0;
    ssize_t n = pread(fd, &e, 8, (off_t)((uintptr_t)v / 4096) * 8);
    close(fd);
    uint64_t pfn = e & ((1ULL << 55) - 1);
    if (n != 8 || !(e >> 63) || pfn == 0) return -1;
    *pa = (pfn * 4096) | ((uintptr_t)v & 0xFFF);
    return 0;
}

static uint64_t virt_to_phys(void *v)
{
    uint64_t pa;
    if (page_phys(v, &pa)) { fprintf(stderr, "pagemap: cannot translate %p (root needed)\n", v); exit(2); }
    return pa;
}

static void civac(volatile void *p, size_t len)
{
    for (size_t o = 0; o < len; o += 64)
        __asm__ volatile("dc civac, %0" ::"r"((char *)p + o) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

// CMA 区：CMA 分配会迁移其中的可移动页，mlock 与 compact_unevictable_allowed 都不阻止，迁移后设备仍写旧的物理页。
// 从 debugfs 读各 CMA 区（/sys/kernel/debug/cma/<名称>/base_pfn 与 count）；无法读取时改用开发板上 reserved CMA 区的已知范围
// 0xCBE00000～0xDBDFFFFF（见 write_ok() 中 PHP_GRF_ITS_TADDR0 的注释），并输出一行 NOTE。返回区数。
#define CMA_MAX 8
static uint64_t cma_lo[CMA_MAX], cma_hi[CMA_MAX];
static int read_ul(const char *path, unsigned long *v)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int ok = fscanf(f, "%lu", v) == 1;
    fclose(f);
    return ok ? 0 : -1;
}
static int cma_ranges(void)
{
    int n = 0;
    DIR *d = opendir("/sys/kernel/debug/cma");
    if (d) {
        struct dirent *de;
        while (n < CMA_MAX && (de = readdir(d))) {
            if (de->d_name[0] == '.') continue;
            char path[300];
            unsigned long base, count;
            snprintf(path, sizeof path, "/sys/kernel/debug/cma/%s/base_pfn", de->d_name);
            if (read_ul(path, &base)) continue;
            snprintf(path, sizeof path, "/sys/kernel/debug/cma/%s/count", de->d_name);
            if (read_ul(path, &count)) continue;
            cma_lo[n] = (uint64_t)base * 4096;
            cma_hi[n] = (uint64_t)(base + count) * 4096;
            n++;
        }
        closedir(d);
    }
    if (n == 0) {
        cma_lo[0] = 0xCBE00000ULL;
        cma_hi[0] = 0xDBE00000ULL;
        n = 1;
        printf("NOTE CMA areas not readable from debugfs: avoiding 0xcbe00000-0xdbdfffff only\n");
    }
    for (int i = 0; i < n; i++) printf("NOTE CMA %#" PRIx64 "-%#" PRIx64 " avoided\n", cma_lo[i], cma_hi[i] - 1);
    fflush(stdout);
    return n;
}
static int in_cma(uint64_t pa, int ncma)
{
    for (int i = 0; i < ncma; i++)
        if (pa >= cma_lo[i] && pa < cma_hi[i]) return 1;
    return 0;
}

// 低地址（< 4 GiB 且不在 CMA 内）页分配选项：
// - max_mib：最多扫描的临时内存总量（MiB）；0 表示不设固定上限，仅受 MemAvailable 安全余量约束。
// - reserve_mib：为系统保留的最低 MemAvailable 安全余量（MiB，默认 512 MiB；MemTotal < 2 GiB 时自动按 MemTotal/4 缩减），
//   每批分配前重读 /proc/meminfo，避免在大内存机器上扫描 Normal 区时触发 OOM killer。
#define LOW_CHUNK_BYTES       (64UL << 20)    // 每批 64 MiB
#define LOW_STEP_PAGES        1024UL          // 每步触摸并批量查询 1024 页（4 MiB），命中即止
#define LOW_MIN_CHUNK_BYTES   (4UL << 20)     // 剩余安全空间低于 4 MiB 时不再继续分批
#define LOW_DEFAULT_RESERVE_MIB 512ULL
#define LOW_MAX_OPT_MIB       (1ULL << 20)    // 上限 1 TiB，防止换算字节时溢出
#define LOW_PHYS_MIN          0x200000ULL     // 避开低 2 MiB（固件与 BL31）
#define LOW_PHYS_MAX          0xF0000000ULL   // RK3588 4 GiB 以下 DRAM 上界（以上为外设 MMIO）

struct low_opts {
    uint64_t max_mib;
    uint64_t reserve_mib;
    int reserve_set;
};

struct low_chunk {
    char *ptr;
    size_t len;
};

static int parse_u64_mib(const char *s, uint64_t *out)
{
    if (!s || s[0] < '0' || s[0] > '9') return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno || !end || *end != '\0' || v > LOW_MAX_OPT_MIB) return -1;
    *out = (uint64_t)v;
    return 0;
}

static int low_opts_init(struct low_opts *opt)
{
    opt->max_mib = 0;
    opt->reserve_mib = LOW_DEFAULT_RESERVE_MIB;
    opt->reserve_set = 0;
    const char *e = getenv("MSIPROBE_LOW_MAX_MIB");
    if (e && *e) {
        if (parse_u64_mib(e, &opt->max_mib)) {
            fprintf(stderr, "invalid MSIPROBE_LOW_MAX_MIB='%s'\n", e);
            return -1;
        }
    }
    e = getenv("MSIPROBE_LOW_RESERVE_MIB");
    if (e && *e) {
        if (parse_u64_mib(e, &opt->reserve_mib)) {
            fprintf(stderr, "invalid MSIPROBE_LOW_RESERVE_MIB='%s'\n", e);
            return -1;
        }
        opt->reserve_set = 1;
    }
    return 0;
}

// 解析一个 --max-mib / --reserve-mib 选项（支持 --opt N 与 --opt=N）。
// 返回消耗的参数个数（1 或 2）；未匹配返回 0；参数值非法返回 -1。
static int parse_low_opt_arg(int argc, char **argv, int i, struct low_opts *opt)
{
    const char *a = argv[i];
    if (!strcmp(a, "--max-mib")) {
        if (i + 1 >= argc || parse_u64_mib(argv[i + 1], &opt->max_mib)) return -1;
        return 2;
    }
    if (!strncmp(a, "--max-mib=", 10)) {
        if (parse_u64_mib(a + 10, &opt->max_mib)) return -1;
        return 1;
    }
    if (!strcmp(a, "--reserve-mib")) {
        if (i + 1 >= argc || parse_u64_mib(argv[i + 1], &opt->reserve_mib)) return -1;
        opt->reserve_set = 1;
        return 2;
    }
    if (!strncmp(a, "--reserve-mib=", 14)) {
        if (parse_u64_mib(a + 14, &opt->reserve_mib)) return -1;
        opt->reserve_set = 1;
        return 1;
    }
    return 0;
}

// 读取 /proc/meminfo 的 MemAvailable（字节）与 MemTotal（字节）；无 MemAvailable 字段时回退为 MemFree+Buffers+Cached。
static int read_meminfo_bytes(uint64_t *avail_out, uint64_t *total_out)
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return -1;
    char line[256];
    uint64_t total = 0, avail = 0, mfree = 0, bufs = 0, cached = 0;
    int has_total = 0, has_avail = 0, has_free = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long long kb = 0;
        if (!strncmp(line, "MemTotal:", 9) && sscanf(line + 9, "%llu", &kb) == 1) {
            total = (uint64_t)kb * 1024ULL;
            has_total = 1;
        } else if (!strncmp(line, "MemAvailable:", 13) && sscanf(line + 13, "%llu", &kb) == 1) {
            avail = (uint64_t)kb * 1024ULL;
            has_avail = 1;
        } else if (!strncmp(line, "MemFree:", 8) && sscanf(line + 8, "%llu", &kb) == 1) {
            mfree = (uint64_t)kb * 1024ULL;
            has_free = 1;
        } else if (!strncmp(line, "Buffers:", 8) && sscanf(line + 8, "%llu", &kb) == 1) {
            bufs = (uint64_t)kb * 1024ULL;
        } else if (!strncmp(line, "Cached:", 7) && sscanf(line + 7, "%llu", &kb) == 1) {
            cached = (uint64_t)kb * 1024ULL;
        }
    }
    fclose(f);
    if (!has_avail) {
        if (!has_free) return -1;
        avail = mfree + bufs + cached;
    }
    if (avail_out) *avail_out = avail;
    if (total_out) *total_out = has_total ? total : 0;
    return 0;
}

static void free_low_chunks(struct low_chunk *chunks, size_t nchunks, char *keep_page)
{
    for (size_t i = 0; i < nchunks; i++) {
        char *p = chunks[i].ptr;
        size_t len = chunks[i].len;
        if (keep_page && keep_page >= p && keep_page < p + len) {
            size_t head = (size_t)(keep_page - p);
            if (head > 0) (void)munmap(p, head);
            size_t tail_off = head + 4096;
            if (tail_off < len) (void)munmap(keep_page + 4096, len - tail_off);
        } else {
            (void)munmap(p, len);
        }
    }
    free(chunks);
}

// 锁定一页内存。
// low == 0：直接分配并锁定 1 页。
// low != 0：在 12/16 GB 等大内存机器上，Linux 会优先从 4 GiB 以上的 ZONE_NORMAL 分配。按 64 MiB 分批动态申请普通匿名页
// （不 mlock 临时占位页，避免锁住数 GiB 内存引发内核压力），每 4 MiB 步进触摸并批量读取 /proc/self/pagemap；
// 一旦找到物理地址在 [0x200000, 0xF0000000) 且不在 CMA 区内的页，立即 mlock 该页并 munmap 其余全部临时缓冲，仅保留命中页。
// 每批分配前重读 /proc/meminfo 的 MemAvailable，确保至少保留安全余量（默认 512 MiB），不触发 OOM killer。
static volatile uint32_t *lock_page(int low, const struct low_opts *opt_in)
{
    if (!low) {
        char *area = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_LOCKED | MAP_POPULATE, -1, 0);
        if (area == MAP_FAILED) { perror("mmap"); return NULL; }
        if (mlock(area, 4096)) { perror("mlock"); (void)munmap(area, 4096); return NULL; }
        return (volatile uint32_t *)area;
    }

    struct low_opts opt;
    if (opt_in) {
        opt = *opt_in;
    } else if (low_opts_init(&opt)) {
        return NULL;
    }

    int ncma = cma_ranges();
    int pm_fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (pm_fd < 0) { perror("open /proc/self/pagemap"); return NULL; }

    uint64_t avail = 0, total = 0;
    int have_meminfo = (read_meminfo_bytes(&avail, &total) == 0);
    uint64_t reserve_bytes = opt.reserve_mib << 20;
    if (!opt.reserve_set && have_meminfo && total > 0 && total < (2ULL << 30)) {
        uint64_t quarter = (total / 4) & ~((1ULL << 20) - 1);
        if (quarter < (64ULL << 20)) quarter = 64ULL << 20;
        if (quarter < reserve_bytes) reserve_bytes = quarter;
    }
    uint64_t max_bytes = opt.max_mib << 20;
    if (!have_meminfo && max_bytes == 0) {
        max_bytes = 256ULL << 20;
        printf("NOTE /proc/meminfo unreadable: capping low-page scan at 256 MiB\n");
        fflush(stdout);
    }

    struct low_chunk *chunks = NULL;
    size_t nchunks = 0, cap_chunks = 0;
    uint64_t total_alloc = 0, scanned_bytes = 0;
    const char *stop_why = "allocation limit reached";
    uint64_t pm[LOW_STEP_PAGES];

    for (;;) {
        if (have_meminfo && read_meminfo_bytes(&avail, NULL) != 0) {
            have_meminfo = 0;
            if (max_bytes == 0) {
                stop_why = "/proc/meminfo became unreadable";
                break;
            }
        }

        uint64_t want = LOW_CHUNK_BYTES;
        if (max_bytes > 0) {
            if (total_alloc >= max_bytes || max_bytes - total_alloc < 4096) {
                stop_why = "max-mib limit reached";
                break;
            }
            if (want > max_bytes - total_alloc) want = (max_bytes - total_alloc) & ~4095ULL;
        }
        if (have_meminfo) {
            if (avail <= reserve_bytes || avail - reserve_bytes < LOW_MIN_CHUNK_BYTES) {
                stop_why = "MemAvailable safety reserve reached";
                break;
            }
            uint64_t safe = (avail - reserve_bytes) & ~4095ULL;
            if (want > safe) want = safe;
        }
        if (want < 4096) {
            stop_why = "remaining budget smaller than one page";
            break;
        }

        if (nchunks == cap_chunks) {
            size_t new_cap = cap_chunks ? cap_chunks * 2 : 64;
            struct low_chunk *nc = realloc(chunks, new_cap * sizeof *nc);
            if (!nc) {
                perror("realloc");
                stop_why = "out of heap memory";
                break;
            }
            chunks = nc;
            cap_chunks = new_cap;
        }

        char *p = mmap(NULL, (size_t)want, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            perror("mmap");
            stop_why = "mmap failed";
            break;
        }
#ifdef MADV_NOHUGEPAGE
        (void)madvise(p, (size_t)want, MADV_NOHUGEPAGE);
#endif
        chunks[nchunks].ptr = p;
        chunks[nchunks].len = (size_t)want;
        nchunks++;
        total_alloc += want;

        size_t chunk_pages = (size_t)(want / 4096);
        for (size_t pg = 0; pg < chunk_pages; pg += LOW_STEP_PAGES) {
            size_t cnt = chunk_pages - pg;
            if (cnt > LOW_STEP_PAGES) cnt = LOW_STEP_PAGES;
            char *base = p + pg * 4096;
            for (size_t j = 0; j < cnt; j++) base[j * 4096] = 1;
            scanned_bytes += (uint64_t)cnt * 4096ULL;

            size_t pm_bytes = cnt * sizeof(uint64_t);
            off_t pm_off = (off_t)(((uintptr_t)base / 4096) * sizeof(uint64_t));
            ssize_t nr = pread(pm_fd, pm, pm_bytes, pm_off);
            if (nr != (ssize_t)pm_bytes) {
                fprintf(stderr, "pagemap: cannot read translation at %p (root needed)\n", (void *)base);
                close(pm_fd);
                free_low_chunks(chunks, nchunks, NULL);
                return NULL;
            }
            for (size_t j = 0; j < cnt; j++) {
                uint64_t e = pm[j];
                if (!(e >> 63)) continue;
                uint64_t pfn = e & ((1ULL << 55) - 1);
                if (pfn == 0) {
                    fprintf(stderr, "pagemap: cannot translate %p (root needed)\n", (void *)(base + j * 4096));
                    close(pm_fd);
                    free_low_chunks(chunks, nchunks, NULL);
                    return NULL;
                }
                uint64_t pa = pfn * 4096ULL;
                if (pa >= LOW_PHYS_MIN && pa < LOW_PHYS_MAX && !in_cma(pa, ncma)) {
                    char *hit = base + j * 4096;
                    if (mlock(hit, 4096)) {
                        perror("mlock");
                        close(pm_fd);
                        free_low_chunks(chunks, nchunks, NULL);
                        return NULL;
                    }
                    close(pm_fd);
                    free_low_chunks(chunks, nchunks, hit);
                    uint64_t pa2 = 0;
                    if (page_phys(hit, &pa2) != 0 || pa2 != pa) {
                        fprintf(stderr, "pagemap: locked page moved during unmap (%#" PRIx64 " -> %#" PRIx64 ")\n", pa, pa2);
                        (void)munmap(hit, 4096);
                        return NULL;
                    }
                    printf("NOTE low page %#" PRIx64 " locked after scanning %.1f MiB (temporary buffers released)\n",
                           pa, (double)scanned_bytes / (1024.0 * 1024.0));
                    fflush(stdout);
                    return (volatile uint32_t *)hit;
                }
            }
        }
    }

    close(pm_fd);
    free_low_chunks(chunks, nchunks, NULL);
    fprintf(stderr, "no page below 4GB outside CMA after scanning %.1f MiB (%s; MemAvailable=%.1f MiB, reserve=%" PRIu64 " MiB)\n",
            (double)scanned_bytes / (1024.0 * 1024.0), stop_why,
            have_meminfo ? (double)avail / (1024.0 * 1024.0) : -1.0, reserve_bytes >> 20);
    return NULL;
}

static int cmd_dram(int secs, int low, const struct low_opts *opt)
{
    volatile uint32_t *buf = lock_page(low, opt);
    if (!buf) return 2;
    for (int i = 0; i < 1024; i++) buf[i] = 0x5a5a5a5a;
    civac(buf, 4096);
    uint64_t pa = virt_to_phys((void *)buf);
    printf("PHYS %#" PRIx64 "\n", pa);
    fflush(stdout);
    int changed = 0;
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        civac(buf, 4096);
        for (int i = 0; i < 1024; i++) {
            if (buf[i] != 0x5a5a5a5a) {
                printf("CHANGED +%#05x = %08" PRIx32 "\n", i * 4, buf[i]);
                buf[i] = 0x5a5a5a5a;
                civac(&buf[i], 4);
                changed++;
            }
        }
        fflush(stdout);
        clock_gettime(CLOCK_MONOTONIC, &t);
        if (t.tv_sec - t0.tv_sec >= secs) break;
        usleep(20000);
    }
    uint64_t pa2 = virt_to_phys((void *)buf);
    printf("RESULT changed=%d phys_start=%#" PRIx64 " phys_end=%#" PRIx64 " %s\n", changed, pa, pa2, pa == pa2 ? "same-page" : "PAGE-MOVED");
    return 0;
}

// GICD 写入都经 write_ok() 放行。
static void gicd_w32(volatile uint32_t *g, unsigned long off, uint32_t v)
{
    if (!write_ok(GICD_BASE + off, v)) { fprintf(stderr, "refused: write %#x to %#lx\n", v, GICD_BASE + off); exit(2); }
    g[off / 4] = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

// 撤掉一个保留 SPI 的挂起：电平触发时 SETSPI 置的状态要用 CLRSPI 撤，再清锁存的挂起位。Linux 未接管的 SPI 是否为电平
// 触发未确认。依据：BL31 初始化时 TF-A 把全部 SPI 设为电平触发（arm-trusted-firmware 的 gicv3_spis_config_defaults）；
// 此后 UEFI 与 Linux 是否改写，没有开发板上的读数。gic 子命令输出的 ICFGR28～31 可供查看。
static void spi_clear(volatile uint32_t *g, unsigned intid)
{
    gicd_w32(g, 0x48, intid);
    gicd_w32(g, 0x280 + 4 * (intid / 32), 1u << (intid % 32));
}

static int spi_pending(volatile uint32_t *g, unsigned intid)
{
    return (g[(0x200 + 4 * (intid / 32)) / 4] >> (intid % 32)) & 1;
}

static int spi_enabled(volatile uint32_t *g, unsigned intid)
{
    return (g[(0x100 + 4 * (intid / 32)) / 4] >> (intid % 32)) & 1;
}

// fwd 的标准输入：仅一行 quit 使 fwd 退出。
// 终端的 SIGINT、SIGQUIT 发给整个前台进程组；SIGHUP、SIGTERM 可能与调用方同时到达。
// 当 fwd 先于调用方恢复设备的 MSI 退出时，锁定页归还内核，设备随后的 MSI 写入落在内核重新分配的内存上。
// 因此 fwd 忽略这四个信号，仅在调用方恢复并读回确认 MSI 之后发来的 quit 行上退出。
// 当标准输入读到 EOF 时，调用方已不在，无法确认 MSI 已恢复：fwd 继续持有该页，输出一行 WARNING。
// 限制：此后只能在确认设备的 MSI 已恢复（或重启开发板）之后，用 SIGKILL 结束 fwd。
enum { FWD_IN_NONE, FWD_IN_QUIT, FWD_IN_EOF };

// 把一行告警同时写入内核日志（/dev/kmsg，级别 warning）。失败时忽略。
static void kmsg(const char *line)
{
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[300];
    int n = snprintf(buf, sizeof buf, "<4>msiprobe: %s", line);
    if (n > 0) { ssize_t w = write(fd, buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1); (void)w; }
    close(fd);
}

static int fwd_stdin(void)
{
    static char line[64];
    static size_t len;
    struct pollfd p = { .fd = 0, .events = POLLIN };
    if (poll(&p, 1, 0) <= 0) return FWD_IN_NONE;
    if (p.revents & POLLNVAL) return FWD_IN_EOF;
    if (!(p.revents & (POLLIN | POLLHUP | POLLERR))) return FWD_IN_NONE;
    char c[64];
    ssize_t n = read(0, c, sizeof c);
    if (n == 0) return FWD_IN_EOF;
    if (n < 0) return (errno == EINTR || errno == EAGAIN) ? FWD_IN_NONE : FWD_IN_EOF;
    for (ssize_t i = 0; i < n; i++) {
        if (c[i] != '\n') {
            if (len < sizeof line - 1) line[len++] = c[i];
            continue;
        }
        line[len] = 0;
        len = 0;
        if (!strcmp(line, "quit")) return FWD_IN_QUIT;
    }
    return FWD_IN_NONE;
}

static int cmd_fwd(unsigned intid, const struct low_opts *opt)
{
    if (!spi_ok(intid)) { fprintf(stderr, "refused: INTID %u is not a reserved SPI (456-511 except 468)\n", intid); return 2; }
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    volatile uint32_t *g = map_phys(GICD_BASE, 0x1000, PROT_READ | PROT_WRITE);
    if (spi_enabled(g, intid)) { fprintf(stderr, "refused: INTID %u is enabled (someone uses it)\n", intid); return 2; }
    volatile uint32_t *buf = lock_page(1, opt);
    if (!buf) return 2;
    for (int i = 0; i < 1024; i++) buf[i] = 0;
    civac(buf, 4096);
    uint64_t pa = virt_to_phys((void *)buf);
    spi_clear(g, intid);
    printf("PHYS %#" PRIx64 " DOORBELL %#" PRIx64 " INTID %u\n", pa, pa + 0x40, intid);
    fflush(stdout);
    volatile uint32_t *db = &buf[0x40 / 4];
    int rings = 0, pend = 0, other = 0, eof = 0, moved = 0;
    for (unsigned long loop = 0; ; loop++) {
        if (!eof) {
            int in = fwd_stdin();
            if (in == FWD_IN_QUIT) break;
            if (in == FWD_IN_EOF) {
                char msg[200];
                eof = 1;
                snprintf(msg, sizeof msg, "WARNING stdin closed without quit: keeping the page locked; restore the device MSI, then kill -9 %d\n", (int)getpid());
                fputs(msg, stdout);
                fflush(stdout);
                kmsg(msg);
            }
        }
        // 页面压缩与透明大页可能迁移已锁定的页（mlock 不阻止迁移）：每 100 轮（约 20 ms）核对一次物理页
        uint64_t now;
        if (!moved && loop % 100 == 0 && page_phys((void *)buf, &now) == 0 && now != pa) {
            char msg[200];
            moved = 1;
            snprintf(msg, sizeof msg, "PAGE-MOVED from %#" PRIx64 " to %#" PRIx64 ": restore the device MSI now and reboot\n", pa, now);
            fputs(msg, stdout);
            fflush(stdout);
            kmsg(msg);
        }
        civac(db, 4);
        uint32_t v = *db;
        if (v) {
            *db = 0;                  // 先清零
            civac(db, 4);             // 写回 DRAM
            (void)*db;                // 读回
            __asm__ volatile("dsb sy" ::: "memory");
            gicd_w32(g, 0x40, intid); // 再触发
            int p = 0;
            for (int k = 0; k < 100 && !(p = spi_pending(g, intid)); k++) usleep(10);
            printf("RING value=%08" PRIx32 " pending=%d\n", v, p);
            spi_clear(g, intid);
            rings++;
            pend += p;
        }
        usleep(200);
    }
    civac(buf, 4096);
    for (int i = 0; i < 1024; i++) if (buf[i]) other++;
    uint64_t pa2 = 0;
    int same = !moved && page_phys((void *)buf, &pa2) == 0 && pa2 == pa;
    printf("RESULT rings=%d pending=%d other_dwords_nonzero=%d %s pending_now=%d\n", rings, pend, other,
           same ? "same-page" : "PAGE-MOVED", spi_pending(g, intid));
    fflush(stdout);
    return 0;
}

// 门铃块状态页（偏移与固件 MsiDoorbell.h 一致）
static int cmd_dbstat(void)
{
    volatile uint32_t *st = map_phys(DB_BLOCK, 0x1000, PROT_READ);
    static const char *const name[] = { "signature", "version", "heartbeat", "forwarded", "refused", "flags",
                                        "first_intid", "slot_count", "mask_lo", "mask_hi", "fault" };
    for (int i = 0; i < 11; i++) printf("%-12s %08" PRIx32 "\n", name[i], st[i]);
    uint32_t h0 = st[2];
    sleep(1);
    uint32_t h1 = st[2];
    int running = st[0] == 0x4244534DU && h1 != h0;
    printf("heartbeat/s  %" PRIu32 " %s\n", h1 - h0, running ? "RUNNING" : "NOT-RUNNING");
    return running ? 0 : 3;
}

// 门铃块由固件预留：易失变量 MsiDoorbellStatus 的 Status 为 1（固件已发布 GIC MSI Frame）、BlockBase 为 0x07FC0000，
// 且 /proc/iomem 中有一个顶层的 reserved 区间覆盖整个门铃块。arm64 Linux 以 EFI 启动时，把 EfiReservedMemoryType 的内存
// 标为 nomap，在 /proc/iomem 中显示为顶层的 reserved，而不是 System RAM [推断]。缩进的 reserved 是 System RAM 中由内核
// 自己保留的内存，不算。
// 当块未预留时，这段内存归 Linux 使用，写门铃字会破坏其中的数据。why 返回不成立的原因。
#define DB_STATUS_VAR "/sys/firmware/efi/efivars/MsiDoorbellStatus-10f41c33-a468-42cd-85ee-7043213f73a3"
static int db_reserved(char *why, size_t len)
{
    unsigned char b[4 + 16];   // 4 字节变量属性，其后为 Status、Detail、BlockBase
    FILE *f = fopen(DB_STATUS_VAR, "rb");
    if (!f) { snprintf(why, len, "MsiDoorbellStatus absent"); return 0; }
    size_t n = fread(b, 1, sizeof b, f);
    fclose(f);
    if (n != sizeof b) { snprintf(why, len, "MsiDoorbellStatus too short"); return 0; }
    uint32_t status;
    uint64_t base;
    memcpy(&status, b + 4, 4);
    memcpy(&base, b + 12, 8);
    if (status != 1 || base != DB_BLOCK) {
        snprintf(why, len, "MsiDoorbellStatus status %u block %#" PRIx64, status, base);
        return 0;
    }
    f = fopen("/proc/iomem", "r");
    if (!f) { snprintf(why, len, "/proc/iomem unreadable"); return 0; }
    char line[256];
    int ok = 0;
    while (!ok && fgets(line, sizeof line, f)) {
        unsigned long lo, hi;
        char name[64];
        ok = line[0] != ' ' && sscanf(line, "%lx-%lx : %63[^\n]", &lo, &hi, name) == 3 && !strcmp(name, "reserved") &&
             lo <= DB_BLOCK && hi >= DB_BLOCK + DB_SIZE - 1;
    }
    fclose(f);
    if (!ok) snprintf(why, len, "/proc/iomem has no top-level reserved range over %#lx-%#lx", DB_BLOCK, DB_BLOCK + DB_SIZE - 1);
    return ok;
}

// MCU 在转发：签名为 MSDB，且心跳在 200 ms 内变化
static int db_running(volatile uint32_t *st)
{
    if (st[0] != 0x4244534DU) return 0;
    uint32_t h0 = st[2];
    for (int ms = 0; ms < 200; ms++) {
        usleep(1000);
        if (st[2] != h0) return st[0] == 0x4244534DU;
    }
    return 0;
}

static int cmd_dbring(unsigned slot)
{
    unsigned intid = DB_FIRST + slot;
    if (slot >= DB_SLOTS || !spi_ok(intid)) { fprintf(stderr, "refused: slot %u\n", slot); return 2; }
    volatile uint32_t *g = map_phys(GICD_BASE, 0x1000, PROT_READ | PROT_WRITE);
    if (spi_enabled(g, intid)) { fprintf(stderr, "refused: INTID %u is enabled (someone uses it)\n", intid); return 2; }
    char why[160];
    if (!db_reserved(why, sizeof why)) { fprintf(stderr, "doorbell block not reserved (%s): doorbell not written\n", why); return 3; }
    volatile uint32_t *st = map_phys(DB_BLOCK, 0x1000, PROT_READ);
    volatile uint32_t *db = map_phys(DB_DOORBELL(slot), 4, PROT_READ | PROT_WRITE);
    if (!db_running(st)) {
        fprintf(stderr, "MCU not forwarding (signature %08" PRIx32 ", heartbeat %08" PRIx32 " not moving): doorbell not written\n", st[0], st[2]);
        return 3;
    }
    spi_clear(g, intid);
    uint32_t f0 = st[3], r0 = st[4];
    if (!write_ok(DB_DOORBELL(slot), intid)) { fprintf(stderr, "refused: doorbell write\n"); return 2; }
    *db = intid;
    __asm__ volatile("dsb sy" ::: "memory");
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    long us = 0;
    while (*db != 0 && us < 100000) {
        usleep(10);
        clock_gettime(CLOCK_MONOTONIC, &t);
        us = (t.tv_sec - t0.tv_sec) * 1000000L + (t.tv_nsec - t0.tv_nsec) / 1000;
    }
    int p = 0;
    for (int k = 0; k < 100 && !(p = spi_pending(g, intid)); k++) usleep(10);
    printf("slot %u INTID %u doorbell=%08" PRIx32 " after %ld us, pending=%d, forwarded +%" PRIu32 ", refused +%" PRIu32 "\n",
           slot, intid, *db, us, p, st[3] - f0, st[4] - r0);
    spi_clear(g, intid);
    int pass = *db == 0 && p;
    printf("RESULT %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 3;
}

// SYSTEM_SRAM 安全区 7 的测试字（run-reach-sram7.sh 专用）。
// 非安全 CPU 读写安全区时，防火墙可能拒绝访问；拒绝时读到 0 还是产生外部中止（进程收到 SIGBUS，或 Linux 停止响应）未确认。
// 依据：RK3588 TRM Part 1 中 firewall 仅出现在地址映射表中，未写明拒绝访问时的响应。
// 因此该字不在通用的 r32/w32 放行表中，须写明子命令与确认字 OPEN-TFA：调用方已确认现有固件使用 open TF-A。
// open TF-A 不在区 7 的这个字存放内容（门铃固件的镜像在区 7 开头，栈在区 7 末尾）。
#define SRAM7_WORD 0xFF0FF040UL
static int cmd_sram7(int write, uint32_t v)
{
    volatile uint32_t *r = map_phys(SRAM7_WORD, 4, write ? PROT_READ | PROT_WRITE : PROT_READ);
    if (write) {
        *r = v;
        __asm__ volatile("dsb sy" ::: "memory");
        printf("wrote %#" PRIx32 " to %#lx\n", v, SRAM7_WORD);
    } else {
        printf("%#lx = %08" PRIx32 "\n", SRAM7_WORD, *r);
    }
    return 0;
}

static int read_bitmap(uint32_t *w, int max)
{
    FILE *f = fopen("/sys/kernel/debug/cma/reserved/bitmap", "r");
    if (!f) { perror("cma bitmap"); exit(2); }
    int n = 0;
    unsigned long v;
    while (n < max && fscanf(f, "%lu", &v) == 1) w[n++] = (uint32_t)v;
    fclose(f);
    return n;
}

static void dbsync(int fd, uint64_t flags)
{
    struct dma_buf_sync s = { .flags = flags };
    if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &s)) { perror("DMA_BUF_IOCTL_SYNC"); exit(2); }
}

static int cmd_cma(int mib, int secs)
{
    if (mib <= 0 || mib > 256) {
        fprintf(stderr, "invalid cma MiB %d (must be in 1..256)\n", mib);
        return 2;
    }
    if (secs < 0) {
        fprintf(stderr, "invalid cma secs %d (must be >= 0)\n", secs);
        return 2;
    }
    static uint32_t b0[65536 / 32], b1[65536 / 32];
    FILE *f = fopen("/sys/kernel/debug/cma/reserved/base_pfn", "r");
    unsigned long base_pfn = 0;
    if (!f) { perror("base_pfn"); return 2; }
    int ok_pfn = (fscanf(f, "%lu", &base_pfn) == 1);
    fclose(f);
    if (!ok_pfn) { fprintf(stderr, "base_pfn: parse failed\n"); return 2; }
    int n0 = read_bitmap(b0, 65536 / 32);
    int hfd = open("/dev/dma_heap/reserved", O_RDWR);
    if (hfd < 0) { perror("open heap"); return 2; }
    int rc = 2;
    int dmabuf_fd = -1;
    void *mapped = MAP_FAILED;
    size_t len = (size_t)mib << 20;
    struct dma_heap_allocation_data a = { .len = (uint64_t)len, .fd_flags = O_RDWR | O_CLOEXEC };
    if (ioctl(hfd, DMA_HEAP_IOCTL_ALLOC, &a)) { perror("DMA_HEAP_IOCTL_ALLOC"); goto out; }
    dmabuf_fd = (int)a.fd;
    int n1 = read_bitmap(b1, 65536 / 32);
    long first = -1, last = -1, newbits = 0;
    for (int i = 0; i < n0 && i < n1; i++) {
        uint32_t d = b1[i] & ~b0[i];
        for (int k = 0; k < 32; k++)
            if (d & (1u << k)) { long pg = (long)i * 32 + k; if (first < 0) first = pg; last = pg; newbits++; }
    }
    long want = (long)mib * 256;
    if (first < 0 || newbits != want || last - first + 1 != want) {
        fprintf(stderr, "cannot place the buffer: new bits %ld (want %ld), span %ld..%ld\n", newbits, want, first, last);
        goto out;
    }
    uint64_t pa = (uint64_t)(base_pfn + first) * 4096;
    mapped = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, dmabuf_fd, 0);
    if (mapped == MAP_FAILED) { perror("mmap dmabuf"); goto out; }
    volatile uint32_t *buf = (volatile uint32_t *)mapped;
    dbsync(dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
    for (size_t i = 0; i < len / 4; i++) buf[i] = 0x5a5a5a5a;
    dbsync(dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
    civac(buf, len);
    printf("PHYS %#" PRIx64 " %#zx\n", pa, len);
    fflush(stdout);
    size_t watch = (1u << 20) / 4;   // 起点 +1MiB 那一页
    int changed = 0;
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        dbsync(dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
        civac(&buf[watch], 4096);
        for (size_t i = watch; i < watch + 1024; i++)
            if (buf[i] != 0x5a5a5a5a) { printf("CHANGED +%#zx = %08" PRIx32 "\n", i * 4, buf[i]); buf[i] = 0x5a5a5a5a; civac(&buf[i], 4); changed++; }
        dbsync(dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
        fflush(stdout);
        clock_gettime(CLOCK_MONOTONIC, &t);
        if (t.tv_sec - t0.tv_sec >= secs) break;
        usleep(20000);
    }
    dbsync(dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    civac(buf, len);
    long other = 0;
    for (size_t i = 0; i < len / 4; i++) if (buf[i] != 0x5a5a5a5a && (i < watch || i >= watch + 1024)) other++;
    dbsync(dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    printf("RESULT changed=%d other_dwords_changed=%ld phys=%#" PRIx64 "\n", changed, other, pa);
    rc = 0;
out:
    if (mapped != MAP_FAILED) (void)munmap(mapped, len);
    if (dmabuf_fd >= 0) close(dmabuf_fd);
    close(hfd);
    return rc;
}

static int parse_u64_strict(const char *s, uint64_t *out)
{
    if (!s || !*s || s[0] == '-') return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno || !end || *end != '\0') return -1;
    *out = (uint64_t)v;
    return 0;
}

static int parse_ul_strict(const char *s, unsigned long *out)
{
    uint64_t v = 0;
    if (parse_u64_strict(s, &v) || v > (uint64_t)(unsigned long)-1) return -1;
    *out = (unsigned long)v;
    return 0;
}

static int parse_int_strict(const char *s, int lo, int hi, int *out)
{
    if (!s || !*s) return -1;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 0);
    if (errno || !end || *end != '\0' || v < lo || v > hi) return -1;
    *out = (int)v;
    return 0;
}

// 子命令 msiwin 的实现在单独的文件中，宿主机上可以单独编译测试（见 msiwin.c 末尾）
#include "msiwin.c"

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "msiwin")) return cmd_msiwin(argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "gic")) return cmd_gic();
    if (argc == 4 && !strcmp(argv[1], "w32")) {
        unsigned long pa = 0; uint64_t v = 0;
        if (parse_ul_strict(argv[2], &pa) || parse_u64_strict(argv[3], &v) || v > 0xFFFFFFFFULL) {
            fprintf(stderr, "invalid w32 argument\n"); return 2;
        }
        return cmd_w(pa, v, 32);
    }
    if (argc == 4 && !strcmp(argv[1], "w64")) {
        unsigned long pa = 0; uint64_t v = 0;
        if (parse_ul_strict(argv[2], &pa) || parse_u64_strict(argv[3], &v)) {
            fprintf(stderr, "invalid w64 argument\n"); return 2;
        }
        return cmd_w(pa, v, 64);
    }
    if (argc == 4 && !strcmp(argv[1], "cma")) {
        int mib = 0, secs = 0;
        if (parse_int_strict(argv[2], 1, 256, &mib) || parse_int_strict(argv[3], 0, 86400, &secs)) {
            fprintf(stderr, "invalid cma argument (MiB in 1..256, secs in 0..86400)\n"); return 2;
        }
        return cmd_cma(mib, secs);
    }
    if (argc == 3 && !strcmp(argv[1], "r32")) {
        unsigned long pa = 0;
        if (parse_ul_strict(argv[2], &pa)) { fprintf(stderr, "invalid r32 address\n"); return 2; }
        return cmd_r(pa, 32);
    }
    if (argc == 3 && !strcmp(argv[1], "r64")) {
        unsigned long pa = 0;
        if (parse_ul_strict(argv[2], &pa)) { fprintf(stderr, "invalid r64 address\n"); return 2; }
        return cmd_r(pa, 64);
    }
    if (argc == 6 && !strcmp(argv[1], "opr")) {
        int its = 0, type = 0;
        uint64_t dev = 0, ev = 0;
        if (parse_int_strict(argv[2], 0, 1, &its) || parse_int_strict(argv[3], 0, 15, &type) ||
            parse_u64_strict(argv[4], &dev) || dev > 0xFFFFFFFFULL ||
            parse_u64_strict(argv[5], &ev) || ev > 0xFFFFFFFFULL) {
            fprintf(stderr, "invalid opr argument\n"); return 2;
        }
        return cmd_opr(its, type, (unsigned)dev, (unsigned)ev);
    }
    if (argc >= 3 && !strcmp(argv[1], "dram")) {
        int secs = 0;
        if (parse_int_strict(argv[2], 0, 86400, &secs)) { fprintf(stderr, "invalid dram secs\n"); return 2; }
        if (argc == 3) return cmd_dram(secs, 0, NULL);
        if (!strcmp(argv[3], "low")) {
            struct low_opts opt;
            if (low_opts_init(&opt)) return 2;
            int bad = 0;
            for (int i = 4; i < argc; ) {
                int used = parse_low_opt_arg(argc, argv, i, &opt);
                if (used <= 0) { bad = 1; break; }
                i += used;
            }
            if (!bad) return cmd_dram(secs, 1, &opt);
        }
    }
    if (argc >= 3 && !strcmp(argv[1], "fwd")) {
        struct low_opts opt;
        if (low_opts_init(&opt)) return 2;
        const char *intid_arg = NULL;
        int bad = 0;
        for (int i = 2; i < argc; ) {
            int used = parse_low_opt_arg(argc, argv, i, &opt);
            if (used < 0) { bad = 1; break; }
            if (used > 0) { i += used; continue; }
            if (intid_arg || argv[i][0] == '-') { bad = 1; break; }
            intid_arg = argv[i++];
        }
        if (!bad && intid_arg) {
            uint64_t v = 0;
            if (!parse_u64_strict(intid_arg, &v) && v <= 0xFFFFFFFFULL)
                return cmd_fwd((unsigned)v, &opt);
        }
    }
    if (argc == 2 && !strcmp(argv[1], "dbstat")) return cmd_dbstat();
    if (argc == 3 && !strcmp(argv[1], "dbring")) {
        uint64_t slot = 0;
        if (parse_u64_strict(argv[2], &slot) || slot >= DB_SLOTS) { fprintf(stderr, "invalid dbring slot\n"); return 2; }
        return cmd_dbring((unsigned)slot);
    }
    if (argc == 4 && !strcmp(argv[1], "sram7") && !strcmp(argv[2], "read") && !strcmp(argv[3], "OPEN-TFA"))
        return cmd_sram7(0, 0);
    if (argc == 5 && !strcmp(argv[1], "sram7") && !strcmp(argv[2], "write") && !strcmp(argv[4], "OPEN-TFA")) {
        uint64_t v = 0;
        if (parse_u64_strict(argv[3], &v) || v > 0xFFFFFFFFULL) { fprintf(stderr, "invalid sram7 write value\n"); return 2; }
        return cmd_sram7(1, (uint32_t)v);
    }
    fprintf(stderr, "usage: msiprobe gic | r32|r64 <pa> | w32|w64 <pa> <val> | opr <its> <type> <dev> <ev> | dram <secs> [low [--max-mib N] [--reserve-mib N]] | cma <MiB> <secs>\n"
                    "       | fwd <intid> [--max-mib N] [--reserve-mib N] | dbstat | dbring <slot> | sram7 read OPEN-TFA | sram7 write <val> OPEN-TFA\n"
                    "       | msiwin [-d BDF] [-l LOG] [-L LOCKFD] [-t SECS] [-k SECS] [-f PID] [-o FILE] ADDR_LO ADDR_HI DATA -- CMD...\n"
                    "msiwin protocol %d\n", MW_PROTOCOL);
    return 2;
}
