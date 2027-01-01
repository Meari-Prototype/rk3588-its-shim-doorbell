/** @file
 *
 *  RK3588 GIC-600 ITS 的 EL2 垫片：内部定义，C 代码与汇编共用。
 *  设计说明见本目录的 ItsShim-en.md。
 *
 *  Copyright (c) 2026, Meari
 *
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 **/

#ifndef ITS_SHIM_INTERNAL_H_
#define ITS_SHIM_INTERNAL_H_

#include <Library/ItsShimLib.h>

#define ITS_SHIM_MAX_CPUS   8
#define ITS_SHIM_NUM_ITS    2
#define ITS_SHIM_LOG_SIZE   256
#define ITS_SHIM_LOG_PINNED 32         // 最先的事件（安装、交接、OS 设置 ITS）固定保留，不被覆盖

//
// 垫片内存的布局（ITS_SHIM_BASE 处的 ITS_SHIM_SIZE 字节）。
//
#define ITS_SHIM_STATE_OFFSET    0x00000    // ITS_SHIM_STATE，最大 16 KB
#define ITS_SHIM_S2_L1_OFFSET    0x04000    // stage 2 第 1 级页表，两张连接的表
#define ITS_SHIM_S2_L2HI_OFFSET  0x06000    // 0xC0000000-0xFFFFFFFF 的 stage 2 第 2 级页表
#define ITS_SHIM_S2_L3GIC_OFFSET 0x07000    // GIC 所在 2 MB 区域的 stage 2 第 3 级页表
#define ITS_SHIM_PT_OFFSET       0x08000    // EL2 stage 1 页表，根表在最前
#define ITS_SHIM_PT_PAGES        16
#define ITS_SHIM_STACK_OFFSET    0x18000    // EL2 栈：每核一个保护页，其后为栈
#define ITS_SHIM_STACK_SHIFT     13         // 每核 8 KB：4 KB 保护页（EL2 下不映射）与 4 KB 栈
#define ITS_SHIM_STACK_GUARD     0x1000
#define ITS_SHIM_S2_L2LO_OFFSET  0x28000    // 0x00000000-0x3FFFFFFF 的 stage 2 第 2 级页表
#define ITS_SHIM_S2_L3SHIM_OFFSET 0x29000   // 垫片所在 2 MB 区域的 stage 2 第 3 级页表
#define ITS_SHIM_ESTACK_OFFSET   0x2A000    // 每核一个栈，用于在 EL2 处理的异常
#define ITS_SHIM_ESTACK_SHIFT    10         // 每个 1 KB
#define ITS_SHIM_S2_L3FV_OFFSET  0x2C000    // 固件卷所在各 2 MB 块的 stage 2 第 3 级页表
#define ITS_SHIM_S2_L3FV_PAGES   4
#define ITS_SHIM_PREV_OFFSET     ITS_SHIM_PREV_STATE_OFFSET

//
// EL2 栈的填充图案，使读取垫片内存的工具能够读出栈的最大用量。
//
#define ITS_SHIM_STACK_FILL  0x5354414B5354414BULL   // "KATSKATS"

//
// 垫片在 EL2 下从不映射、也从不清理的 DRAM：TF-A（开头 2 MB）与 OP-TEE
// （0x8400000 处的 16 MB），由 Rk3588Mem.c 预留（ItsShimLib.h 中的 RK3588_TFA_SIZE、
// RK3588_OPTEE_BASE/SIZE）。
//
#define ITS_SHIM_FIRMWARE_END  RK3588_TFA_SIZE
#define ITS_SHIM_OPTEE_BASE    RK3588_OPTEE_BASE
#define ITS_SHIM_OPTEE_END     (RK3588_OPTEE_BASE + RK3588_OPTEE_SIZE)

#define ITS_SHIM_EL2_TTBR    (ITS_SHIM_BASE + ITS_SHIM_PT_OFFSET)
#define ITS_SHIM_STACK_BASE  (ITS_SHIM_BASE + ITS_SHIM_STACK_OFFSET)
#define ITS_SHIM_ESTACK_BASE (ITS_SHIM_BASE + ITS_SHIM_ESTACK_OFFSET)

//
// EL2 转换体制（非 VHE），恒等映射（Arm ARM D8）：
//   MAIR_EL2：Attr0 = Device-nGnRnE（0x00），Attr1 = Device-nGnRE（0x04），
//             Attr2 = Normal Inner/Outer WB 读写分配（0xFF），
//             Attr3 = Normal Inner/Outer Non-cacheable（0x44）
//   TCR_EL2： T0SZ = 25（39 位 VA，从第 1 级开始查找），IRGN0 = ORGN0 = WB 读写分配，
//             SH0 = Inner Shareable，TG0 = 4 KB，PS = 0b010（40 位），RES1 位 31 与 23
//   SCTLR_EL2：M、C、SA、I 以及 RES1 各位（4、5、11、16、18、22、23、28、29）；
//             A = 0（C 代码可能对 Normal 内存做不对齐访问），WXN = 0，EE = 0
//
#define ITS_SHIM_MAIR_EL2   0x44FF0400
#define ITS_SHIM_TCR_EL2    0x80823519
#define ITS_SHIM_SCTLR_EL2  0x30C5183D

//
// VTCR_EL2：T0SZ = 24（40 位 IPA），SL0 = 1（从第 1 级开始查找，使用两张连接的表，
// Arm ARM D8.2.5），IRGN0 = ORGN0 = WB 读写分配，SH0 = Inner Shareable，TG0 = 4 KB，
// PS = 0b010（40 位），RES1 位 31。
//
#define ITS_SHIM_VTCR_EL2  0x80023558

//
// HCR_EL2：VM（位 0，开启 stage 2），SWIO（位 1，在本平台的核上为 RES1），TSC
// （位 19，截获 SMC，以便跟踪 PSCI 调用），RW（位 31，EL1 为 AArch64）。中断与
// SError 不路由到 EL2（IMO、FMO、AMO 为 0），其他均不截获。
//
#define ITS_SHIM_HCR_EL2  0x80080003

//
// 从垫片进入 EL1 时的 EL1 状态：MMU 与数据缓存关闭（SCTLR_EL1 仅含 RES1 位），
// EL1h，D、A、I、F 屏蔽。
//
#define ITS_SHIM_SCTLR_EL1  0x30D00800

#define SCTLR_E0E    BIT24
#define SCTLR_EE     BIT25
#define SCTLR_SPAN   BIT23
#define SCTLR_DSSBS  BIT44
#define ITS_SHIM_SPSR_EL1H  0x3C5

//
// 向量代码建立的异常帧。
//
#define ITS_SHIM_FRAME_SIZE   288
#define ITS_SHIM_FRAME_X30    240
#define ITS_SHIM_FRAME_ELR    248
#define ITS_SHIM_FRAME_SPSR   256
#define ITS_SHIM_FRAME_ESR    264
#define ITS_SHIM_FRAME_FAR    272
#define ITS_SHIM_FRAME_HPFAR  280

//
// ITS_SHIM_CPU 中的偏移。
//
#define ITS_SHIM_CPU_ON_ENTRY      0
#define ITS_SHIM_CPU_RESUME_ENTRY  16
#define ITS_SHIM_CPU_SIZE          64

//
// 副核入口代码经由哪一个入口进入。
//
#define ITS_SHIM_ENTRY_CPU_ON  0
#define ITS_SHIM_ENTRY_RESUME  1

//
// panic 原因，记录在 ITS_SHIM_STATE.Panic 中。
//
#define ITS_SHIM_PANIC_EL2_SYNC     1
#define ITS_SHIM_PANIC_EL2_IRQ      2
#define ITS_SHIM_PANIC_EL2_FIQ      3
#define ITS_SHIM_PANIC_EL2_SERROR   4
#define ITS_SHIM_PANIC_LOW_SERROR   5
#define ITS_SHIM_PANIC_LOW32_ASYNC  6
#define ITS_SHIM_PANIC_LOW_IRQ      7
#define ITS_SHIM_PANIC_LOW_FIQ      8
#define ITS_SHIM_PANIC_TEST         9
#define ITS_SHIM_PANIC_ENTRY        10   // 核经 PSCI 进入时，其序号与其 MPIDR 不符
#define ITS_SHIM_PANIC_ITS_STUCK    11   // 某个 ITS 停在一条命令上（ITS_SHIM_STUCK_PANIC_SECONDS；
                                         // 诊断模式：ITS_SHIM_STUCK_SECONDS）
#define ITS_SHIM_PANIC_TABLE        12   // OS 交给 GIC 的表或 ITT 位于固件内存中（ItsShimInFirmware()）
#define ITS_SHIM_PANIC_NO_ENTRY     13   // 核从挂起调用中恢复，而该调用未提供入口
#define ITS_SHIM_PANIC_STRAY_ON     14   // 核经 CPU_ON 入口进入，而当时没有针对该核的、
                                         // 进行中的 CPU_ON（HandleSmc()）

//
// PSCI（DEN0022）与 SMCCC（DEN0028）的功能号与返回码。
//
#define PSCI_CPU_SUSPEND_32          0x84000001
#define PSCI_CPU_SUSPEND_64          0xC4000001
#define PSCI_CPU_ON_32               0x84000003
#define PSCI_CPU_ON_64               0xC4000003
#define PSCI_AFFINITY_INFO_64        0xC4000004
#define PSCI_AFFINITY_ON             0
#define PSCI_AFFINITY_OFF            1
#define PSCI_AFFINITY_ON_PENDING     2
#define PSCI_SYSTEM_RESET            0x84000009
#define PSCI_CPU_DEFAULT_SUSPEND_32  0x8400000C
#define PSCI_CPU_DEFAULT_SUSPEND_64  0xC400000C
#define PSCI_SYSTEM_SUSPEND_32       0x8400000E
#define PSCI_SYSTEM_SUSPEND_64       0xC400000E
#define PSCI_E_SUCCESS               0
#define PSCI_E_INVALID_PARAMS        ((UINT64)-2)
#define PSCI_E_ALREADY_ON            ((UINT64)-4)
#define PSCI_E_ON_PENDING            ((UINT64)-5)
#define PSCI_E_INTERNAL_FAILURE      ((UINT64)-6)
#define PSCI_E_INVALID_ADDRESS       ((UINT64)-9)

//
// 注册自己的 Non-secure 入口的 SMC 服务：SDEI 与 FF-A 副核入口。TF-A 会在 EL2
// 进入这些入口，从而绕开垫片。功能号按 TF-A v2.15 快照与 v2.16.0 的定义（仅 SMC64：
// include/services/sdei.h 的 is_sdei_fid()；include/services/ffa_svc.h）。
//
#define SDEI_FID_FIRST                 0xC4000020    // SDEI_VERSION
#define SDEI_FID_LAST                  0xC400003F
#define FFA_SECONDARY_EP_REGISTER_64   0xC4000087

//
// 厂商自定义 hypervisor 服务调用（SMCCC owning entity 6），均为快速调用：
// SMCCC 6.2 的通用查询（SMC32）、状态查询（SMC64：返回 64 位值）、保护固件调用
// （ItsShimLib.h 中的 ITS_SHIM_HVC_PROTECT_FIRMWARE）与一个测试调用（SMC32）。
// 调用个数不含通用查询。经 HVC 或 SMC 发出（owning entity 6 从不转发给 EL3）。
//
#define ITS_SHIM_HVC_CALL_COUNT  0x8600FF00
#define ITS_SHIM_HVC_CALL_UID    0x8600FF01
#define ITS_SHIM_HVC_REVISION    0x8600FF03
#define ITS_SHIM_HVC_STATE       0xC6000000    // X0 = 签名，X1 = 状态地址，X2 = 版本，X3 = 大小
#define ITS_SHIM_HVC_TEST_PANIC  0x86000F00    // 仅在 ITS_SHIM_MODE_PROBE 下有效
#define ITS_SHIM_HVC_CALLS       3
#define SMCCC_OWNER_VENDOR_HYP   6
#define SMCCC_NOT_SUPPORTED      MAX_UINT64

//
// ITS_SHIM_HVC_CALL_UID 返回的 UID，以四个 32 位字表示（SMCCC 6.2）：
// 8a0f65df-7f67-482f-9225-d4ad01b937eb。
//
#define ITS_SHIM_UID0  0xDF650F8A
#define ITS_SHIM_UID1  0x2F48677F
#define ITS_SHIM_UID2  0xADD42592
#define ITS_SHIM_UID3  0xEB37B901

//
// ItsShimInstall.c 与 ItsShimTrap.c 共用的 GIC 寄存器，按 GICv3/v4 架构规范
// （IHI 0069）第 12 章。
//
#define GICD_TYPER                0x0004
#define GITS_CTLR                 0x0000
#define GITS_CTLR_ENABLED         BIT0
#define GITS_IIDR                 0x0004
#define GITS_TYPER                0x0008
#define GITS_CBASER               0x0080
#define GITS_CWRITER              0x0088
#define GITS_CREADR               0x0090
#define GITS_BASER0               0x0100
#define GICR_CTLR                 0x0000
#define GICR_IIDR                 0x0004
#define GICR_TYPER                0x0008
#define GICR_TYPER_DIRECT_LPI     BIT3
#define GICR_WAKER                0x0014
#define GICR_FCTLR                0x0020
#define GICR_PWRR                 0x0024
#define GICR_CLASS                0x0028
#define GICR_SETLPIR              0x0040
#define GICR_CLRLPIR              0x0048
#define GICR_PROPBASER            0x0070
#define GICR_PENDBASER            0x0078
#define GICR_INVLPIR              0x00A0
#define GICR_INVALLR              0x00B0
#define GICR_SYNCR                0x00C0
#define GICR_STRIDE               0x20000
#define GICR_CTLR_ENABLE_LPIS     BIT0

//
// GIC-600 的 trace and debug 页（RAS 错误记录，TRM 100336 4.8），即从 GICD 起的
// 第三个 64 KB 页。各页依次为 GICD、GICA、GICT、GICP，然后是 ITS。
//
#define ITS_SHIM_GICT_OFFSET      0x20000
#define GICT_ERR_CTLR(n)          ((n) * 64 + 0x08)
#define GICT_ERR_CTLR_UE          BIT4       // 记录 0：被拒绝的访问得到外部中止（TRM 4.8.2）
#define GICT_ERR_STATUS(n)        ((n) * 64 + 0x10)
#define GICT_ERR_ADDR(n)          ((n) * 64 + 0x18)
#define GICT_ERR_MISC0(n)         ((n) * 64 + 0x20)
#define GICT_ERR_MISC1(n)         ((n) * 64 + 0x28)
#define GICT_ERRGSR               0xE000
#define GICT_PIDR2                0xFFE8
#define GICT_ERRIDR               0xFFC8     // NUM [15:0]：错误记录的个数（TRM 100336 4.8.9，Table 4-55）
#define GICT_RECORDS_MAX          16         // Table 4-55：三个 ITS 时为 16
#define GITS_FCTLR                0x0020
#define GITS_FCTLR_SIP            BIT0
#define GITS_FCTLR_UEE            BIT2
#define GITS_FCTLR_CEE            BIT3
#define GITS_OPR                  0x0028
#define GITS_OPSR                 0x0030

//
// ITS 停在一条命令上超过第一个时限时，看门狗记入日志（ITS_SHIM_LOG_ITS_STUCK；
// 诊断模式下同时 panic）。超过第二个时限时，任何模式下都 panic。ITS 停顿时，
// panic 使开发板复位，下一次启动不运行垫片，OS 不会一直等待。
//
#define ITS_SHIM_STUCK_SECONDS        2
#define ITS_SHIM_STUCK_PANIC_SECONDS  10

//
// GIC-600 实现的 GITS_BASER<n> 寄存器（TRM 100336 Table 4-35：GITS_BASER0 与
// GITS_BASER1；0x0110-0xEFFC 为保留偏移）。
//
#define ITS_SHIM_GIC600_BASERS  2

#ifndef __ASSEMBLER__

typedef struct {
  UINT64    X[31];
  UINT64    Elr;
  UINT64    Spsr;
  UINT64    Esr;
  UINT64    Far;
  UINT64    Hpfar;
} ITS_SHIM_FRAME;

STATIC_ASSERT (sizeof (ITS_SHIM_FRAME) == ITS_SHIM_FRAME_SIZE, "ITS_SHIM_FRAME size");
STATIC_ASSERT (OFFSET_OF (ITS_SHIM_FRAME, X[30]) == ITS_SHIM_FRAME_X30, "ITS_SHIM_FRAME layout");
STATIC_ASSERT (OFFSET_OF (ITS_SHIM_FRAME, Elr) == ITS_SHIM_FRAME_ELR, "ITS_SHIM_FRAME layout");
STATIC_ASSERT (OFFSET_OF (ITS_SHIM_FRAME, Spsr) == ITS_SHIM_FRAME_SPSR, "ITS_SHIM_FRAME layout");
STATIC_ASSERT (OFFSET_OF (ITS_SHIM_FRAME, Esr) == ITS_SHIM_FRAME_ESR, "ITS_SHIM_FRAME layout");
STATIC_ASSERT (OFFSET_OF (ITS_SHIM_FRAME, Far) == ITS_SHIM_FRAME_FAR, "ITS_SHIM_FRAME layout");
STATIC_ASSERT (OFFSET_OF (ITS_SHIM_FRAME, Hpfar) == ITS_SHIM_FRAME_HPFAR, "ITS_SHIM_FRAME layout");

//
// 由一个 GITS_BASERn 寄存器描述的 ITS 表。
//
typedef struct {
  UINT64     Base;
  UINT64     Size;
  UINT32     PageSize;
  UINT32     EntrySize;
  BOOLEAN    Valid;
  BOOLEAN    Indirect;
} ITS_SHIM_TABLE;

typedef struct {
  UINT64            Base;          // ITS 控制页的基址
  UINT64            Cbaser;        // OS 写入的 GITS_CBASER
  UINT64            Baser[8];      // OS 写入的 GITS_BASERn
  UINT32            Written;       // 已写入的寄存器：BIT0 为 CBASER，BIT(1 + n) 为 GITS_BASERn
  UINT32            Cwriter;       // 最后转发的 GITS_CWRITER 偏移（总是小于队列大小）
  UINT32            IttEntrySize;  // 字节
  UINT32            EventIdBits;
  ITS_SHIM_TABLE    DeviceTable;
  ITS_SHIM_TABLE    CollectionTable;
  UINT32            Lock;
  UINT32            StallLogged;   // 已记录 GITS_CREADR.Stalled
  UINT32            ProbeState;    // 0 未开始，1 待执行 Trial，2 已开启 Track，3 完成
  UINT32            ProbeDevice;
  UINT32            ProbeEvent;
  UINT32            StuckLogged;   // 看门狗已针对这一命令队列位置触发
  UINT64            WaitCreadr;    // 首次观察到 OS 等待 GITS_CREADR 时该寄存器的值
  UINT64            WaitSince;     // 当时的 CNTPCT_EL0
  UINT32            BaserPresent;  // BIT(n)：GITS_BASERn 已实现（其 Type 不为 0）
  UINT32            Reserved;
} ITS_SHIM_ITS;

typedef struct {
  UINT64    Propbaser;          // OS 写入的值
  UINT64    Pendbaser;          // OS 写入的值
  UINT32    Written;            // 已写入的寄存器：BIT0 为 PROPBASER，BIT1 为 PENDBASER
  UINT32    Reserved;
} ITS_SHIM_GICR;

//
// PSCI 经垫片启动或唤醒核之后，该核在 OS 中继续执行的位置。CPU_ON 与挂起调用
// 各有自己的槽位；对未关闭的核发出的 CPU_ON 不到达 TF-A 即得到应答（HandleSmc()）。
// 因此，CPU_ON 无法改变挂起的核的恢复位置。OnPending 由占用槽位的 CPU_ON 置位，
// 由该核进入时清除。
//
typedef struct {
  UINT64    OnEntry;            // ITS_SHIM_CPU_ON_ENTRY
  UINT64    OnContext;
  UINT64    ResumeEntry;        // ITS_SHIM_CPU_RESUME_ENTRY
  UINT64    ResumeContext;
  UINT64    LaunchEntry;        // 由该核自己从上面两组之一复制，汇编代码读取
  UINT64    LaunchContext;
  UINT64    Entries;            // 该核经垫片进入的次数
  UINT32    OnPending;
  UINT8     OnBigEndian;        // CPU_ON 调用者的 SCTLR_EL1.EE
  UINT8     ResumeBigEndian;    // 挂起调用者（即本核）的 SCTLR_EL1.EE
  UINT16    Reserved;
} ITS_SHIM_CPU;

STATIC_ASSERT (sizeof (ITS_SHIM_CPU) == ITS_SHIM_CPU_SIZE, "ITS_SHIM_CPU size");
STATIC_ASSERT (OFFSET_OF (ITS_SHIM_CPU, OnEntry) == ITS_SHIM_CPU_ON_ENTRY, "ITS_SHIM_CPU layout");
STATIC_ASSERT (OFFSET_OF (ITS_SHIM_CPU, ResumeEntry) == ITS_SHIM_CPU_RESUME_ENTRY, "ITS_SHIM_CPU layout");

typedef struct {
  UINT64    Type;
  UINT64    Arg[3];
} ITS_SHIM_LOG;

#define ITS_SHIM_LOG_ITS_CBASER    1   // Arg：ITS，值，-
#define ITS_SHIM_LOG_ITS_BASER     2   // Arg：ITS | n << 8，OS 写入的值，硬件采用的值
#define ITS_SHIM_LOG_GICR_PROP     3   // Arg：CPU，值，表大小
#define ITS_SHIM_LOG_GICR_PEND     4   // Arg：CPU，值，表大小
#define ITS_SHIM_LOG_GICR_ENABLE   5   // Arg：CPU，GICR_CTLR，-
#define ITS_SHIM_LOG_MAPD          6   // Arg：ITS | DeviceID << 8，ITT，大小
#define ITS_SHIM_LOG_CPU_ON        7   // Arg：目标，入口，结果
#define ITS_SHIM_LOG_INJECT        8   // Arg：ESR_EL2，FAR，ELR
#define ITS_SHIM_LOG_ITS_CMD       9   // 类型值加 ITS 序号；Arg：命令 DW0、DW1、DW2（不记录 SYNC）
#define ITS_SHIM_LOG_STALL         11  // Arg：ITS，GITS_CREADR，GITS_CWRITER
#define ITS_SHIM_LOG_GICT_ERR      12  // Arg：记录号 | ADDR << 8，STATUS，MISC0
#define ITS_SHIM_LOG_TRIAL         13  // Arg：ITS | DeviceID << 8，EventID，GITS_OPSR
#define ITS_SHIM_LOG_TRACK_ARMED   14  // Arg：ITS | DeviceID << 8，EventID，GITS_OPSR
#define ITS_SHIM_LOG_TRACK_HIT     15  // Arg：ITS | DeviceID << 8，EventID，GITS_OPSR
#define ITS_SHIM_LOG_ITS_HANDOVER  16  // Arg：ITS | GITS_CTLR << 8 | 已清零 GITS_CWRITER << 63，GITS_CWRITER，
                                        //      GITS_CREADR
#define ITS_SHIM_LOG_INSTALL       17  // Arg：0 号核的 GICR_TYPER，ACTLR_EL2，ITS0 的 GITS_TYPER
#define ITS_SHIM_LOG_ITS_STUCK     18  // Arg：ITS | GITS_CREADR [19:0] << 8（位 8 = Stalled）| GITS_CTLR << 32，
                                        //      GITS_CWRITER，GITS_CREADR 处命令的 DW0
#define ITS_SHIM_LOG_GICT_MISC1    19  // Arg：记录号，MISC1，-（紧随 ITS_SHIM_LOG_GICT_ERR）
#define ITS_SHIM_LOG_ITS_STUCK_MEM 20  // Arg：在 EL2 执行 DC IVAC 之后读到的 GITS_CREADR 处命令的 DW0、DW1、DW2
                                        //      （诊断模式，panic 之前）
#define ITS_SHIM_LOG_ITS_CATCHUP   21  // Arg：ITS，垫片的 GITS_CWRITER，硬件的 GITS_CWRITER；OS 使能 ITS 时，
                                        //      垫片处理了这两个位置之间的命令
#define ITS_SHIM_LOG_ITS_VALID     22  // Arg：ITS，GITS_CBASER，交接时清除的 Valid 位（BIT0 为 GITS_CBASER，
                                        //      BIT(1 + n) 为 GITS_BASERn）
#define ITS_SHIM_LOG_PROTECT       23  // Arg：固件卷基址，大小，-
#define ITS_SHIM_LOG_REFUSED       24  // Arg：种类（0 ITS，1 GICR）| 序号 << 8 | 偏移 << 16，值，表大小
#define ITS_SHIM_LOG_REJECTED      25  // 仅记录在 ITS_SHIM_STATE.Rejected 中；Arg：种类 | 序号 << 8 | 偏移 << 16 |
                                        //      大小 << 32 | 写 << 40，写入值，ELR_EL2

//
// 每次启动中 RejectedAccess() 应答的最初若干次访问，连同其地址、宽度与发出访问的
// 指令一起保存，用于追查统计项 ReservedAccesses 的来源。
//
#define ITS_SHIM_REJECTED_RECORDS  32

//
// ItsShimInstall() 不安装垫片（且不是 panic 之后的跳过）时，在垫片内存开头留下的
// 记录。此时这块内存不预留：ItsShimPublishHob() 在同一次启动中、其他代码使用这块
// 内存之前，读取并清除该记录。
//
typedef struct {
  UINT64                  Signature;    // ITS_SHIM_SIGNATURE_OFF
  ITS_SHIM_STATUS_DATA    Status;
} ITS_SHIM_OFF_RECORD;

typedef struct {
  //
  // 统计。多数陷入之后写回 DRAM，使以不可缓存方式映射的观察者（例如 /dev/mem）
  // 能够读到。这一部分、日志与 panic 各字段的布局是提供给外部读取工具与上一次
  // 启动副本的 ABI：修改布局时同时修改 ITS_SHIM_VERSION。
  //
  UINT64            Signature;
  UINT32            Version;
  UINT32            StateSize;
  UINT64            Traps;
  UINT64            MmioReads;
  UINT64            MmioWrites;
  UINT64            Commands;
  UINT64            Mapd;
  UINT64            Smc;
  UINT64            Hvc;
  UINT64            Decoded;    // 经指令译码模拟的 MMIO 访问（ESR.ISV = 0）
  UINT64            Injected;   // 注入 EL1 的中止
  UINT64            CpuEntries;
  UINT64            Panic;
  UINT64            PanicEsr;
  UINT64            PanicElr;
  UINT64            PanicFar;
  UINT64            PanicCpu;
  UINT64            LogHead;
  UINT64            MaxTrapTicks;   // 处理时间最长的一次陷入，单位为 CNTPCT_EL0 计数（不含 SMC 转发）
  UINT64            MaxTrapEsr;     // 该次陷入的 ESR_EL2
  UINT64            CounterFreq;    // CNTFRQ_EL0
  UINT64            Mode;           // 安装时读到的 ItsShimMode
  UINT64            ReservedAccesses;   // 对保留偏移的访问，按读为零、写被忽略模拟
  UINT64            Refused;            // 被拒绝的表基址寄存器写入（ItsShimInFirmware()）
  UINT64            Reserved[8];

  //
  // 事件日志，各条目与统计一样写回 DRAM。
  //
  ITS_SHIM_LOG      Log[ITS_SHIM_LOG_SIZE];

  //
  // ReservedAccesses 计入的前 ITS_SHIM_REJECTED_RECORDS 次访问
  // （ITS_SHIM_LOG_REJECTED），以该计数为下标。属于上一次启动副本的一部分。
  //
  ITS_SHIM_LOG      Rejected[ITS_SHIM_REJECTED_RECORDS];

  //
  // 配置与模拟的状态。
  //
  UINT64            BankCount;
  UINT64            Bank[RK3588_MAX_DRAM_BANKS][2];  // DRAM，[起始, 结束)
  UINT32            GicdIdBits;
  UINT32            GicrLock;
  UINT64            Prop;           // LPI 属性表：基址 | IdBits（一个 64 位值，读取时不加锁）
  UINT32            ProbeLock;
  UINT32            GictErrors;     // 已记入日志的 GICT 错误记录数
  UINT32            GictAccessible; // 从 Non-secure 侧读取时，GICT 页表现为已实现
  UINT32            GictRecords;    // GICT_ERRIDR.NUM，最大为 GICT_RECORDS_MAX
  UINT32            DirectLpi;      // GICR_TYPER.DirectLPI：Direct LPI 寄存器存在
  UINT32            FvProtected;    // 已执行 ITS_SHIM_HVC_PROTECT_FIRMWARE
  ITS_SHIM_ITS      Its[ITS_SHIM_NUM_ITS];
  ITS_SHIM_GICR     Gicr[ITS_SHIM_MAX_CPUS];
  ITS_SHIM_CPU      Cpu[ITS_SHIM_MAX_CPUS] __attribute__ ((aligned (64)));   // 每个占一个缓存行
} ITS_SHIM_STATE;

#define ITS_SHIM_STATS_SIZE  OFFSET_OF (ITS_SHIM_STATE, Log)

STATIC_ASSERT (ITS_SHIM_STATS_SIZE == 256, "ITS_SHIM_STATE statistics");
STATIC_ASSERT (OFFSET_OF (ITS_SHIM_STATE, Panic) == ITS_SHIM_STATE_PANIC_OFFSET, "ITS_SHIM_STATE.Panic");
STATIC_ASSERT (OFFSET_OF (ITS_SHIM_STATE, Version) == 8, "ITS_SHIM_STATE.Version");
STATIC_ASSERT ((OFFSET_OF (ITS_SHIM_STATE, Log) % 32) == 0, "ITS_SHIM_STATE.Log alignment");
STATIC_ASSERT ((OFFSET_OF (ITS_SHIM_STATE, Cpu) % 64) == 0, "ITS_SHIM_STATE.Cpu alignment");
STATIC_ASSERT (sizeof (ITS_SHIM_STATE) <= ITS_SHIM_S2_L1_OFFSET, "ITS_SHIM_STATE too large");

//
// 上一次启动保留的内容：统计、日志与被拒绝访问的记录，它们位于 ITS_SHIM_STATE 的开头。
//
#define ITS_SHIM_PREV_SIZE  OFFSET_OF (ITS_SHIM_STATE, BankCount)

STATIC_ASSERT (
  OFFSET_OF (ITS_SHIM_STATE, Rejected) == ITS_SHIM_STATS_SIZE + ITS_SHIM_LOG_SIZE * sizeof (ITS_SHIM_LOG),
  "ITS_SHIM_STATE.Rejected follows the log"
  );
STATIC_ASSERT (
  ITS_SHIM_PREV_SIZE == OFFSET_OF (ITS_SHIM_STATE, Rejected) + ITS_SHIM_REJECTED_RECORDS * sizeof (ITS_SHIM_LOG),
  "ITS_SHIM_STATE: the previous boot copy ends with the rejected access records"
  );
STATIC_ASSERT (sizeof (ITS_SHIM_OFF_RECORD) <= SIZE_4KB, "ITS_SHIM_OFF_RECORD");

STATIC_ASSERT (ITS_SHIM_PT_OFFSET + ITS_SHIM_PT_PAGES * SIZE_4KB <= ITS_SHIM_STACK_OFFSET,
  "ITS shim layout: page tables");
STATIC_ASSERT (ITS_SHIM_STACK_OFFSET + (ITS_SHIM_MAX_CPUS << ITS_SHIM_STACK_SHIFT) <= ITS_SHIM_S2_L2LO_OFFSET,
  "ITS shim layout: stacks");
STATIC_ASSERT (ITS_SHIM_ESTACK_OFFSET + (ITS_SHIM_MAX_CPUS << ITS_SHIM_ESTACK_SHIFT) <= ITS_SHIM_S2_L3FV_OFFSET,
  "ITS shim layout: exception stacks");
STATIC_ASSERT (ITS_SHIM_S2_L3FV_OFFSET + ITS_SHIM_S2_L3FV_PAGES * SIZE_4KB <= ITS_SHIM_PREV_OFFSET,
  "ITS shim layout: stage 2 tables of the firmware volume");
STATIC_ASSERT (ITS_SHIM_PREV_OFFSET + ITS_SHIM_PREV_SIZE <= ITS_SHIM_SIZE, "ITS shim layout: previous boot copy");
STATIC_ASSERT ((ITS_SHIM_BASE & (SIZE_2MB - 1)) + ITS_SHIM_SIZE <= SIZE_2MB,
  "ITS shim memory must not cross a 2 MB boundary");
STATIC_ASSERT (ITS_SHIM_BASE + ITS_SHIM_SIZE <= SIZE_1GB, "ITS shim memory must be in the first 1 GB");
STATIC_ASSERT (ITS_SHIM_BASE >= ITS_SHIM_FIRMWARE_END, "ITS shim memory overlaps TF-A");
STATIC_ASSERT (ITS_SHIM_BASE + ITS_SHIM_SIZE <= ITS_SHIM_OPTEE_BASE, "ITS shim memory overlaps OP-TEE");

#define ITS_SHIM_STATE_PTR  ((ITS_SHIM_STATE *)(UINTN)(ITS_SHIM_BASE + ITS_SHIM_STATE_OFFSET))

//
// EL2 代码在其中原地执行的固件卷（Rk3588Mem.c 在内存图中将其预留为 "UEFI FV"），
// 以及覆盖固件卷的各个 stage 2 2 MB 块。这些块以第 3 级页表映射，使
// ITS_SHIM_HVC_PROTECT_FIRMWARE 能够修改固件卷的各页。
//
#define ITS_SHIM_FV_BASE      ((UINT64)FixedPcdGet64 (PcdFvBaseAddress))
#define ITS_SHIM_FV_END       (ITS_SHIM_FV_BASE + FixedPcdGet32 (PcdFvSize))
#define ITS_SHIM_FV_L3_BASE   (ITS_SHIM_FV_BASE & ~(UINT64)(SIZE_2MB - 1))
#define ITS_SHIM_FV_L3_COUNT  ((ALIGN_VALUE (ITS_SHIM_FV_END, SIZE_2MB) - ITS_SHIM_FV_L3_BASE) / SIZE_2MB)

STATIC_ASSERT (ITS_SHIM_FV_L3_COUNT <= ITS_SHIM_S2_L3FV_PAGES, "ITS shim: firmware volume spans too many 2 MB blocks");
STATIC_ASSERT (ALIGN_VALUE (ITS_SHIM_FV_END, SIZE_2MB) <= (ITS_SHIM_BASE & ~(UINT64)(SIZE_2MB - 1)),
  "ITS shim: firmware volume shares a 2 MB block with the shim memory");
STATIC_ASSERT ((ITS_SHIM_FV_BASE % SIZE_4KB) == 0, "ITS shim: firmware volume not page aligned");

STATIC_ASSERT (ITS_SHIM_LOG_PINNED < ITS_SHIM_LOG_SIZE, "ITS shim log: pinned part");

/**
  事件号 Seq 在日志中的位置：前 ITS_SHIM_LOG_PINNED 个事件的位置固定，其余事件
  在日志的其余部分中循环使用位置。
**/
STATIC inline
UINTN
ItsShimLogSlot (
  IN UINT64  Seq
  )
{
  return (Seq < ITS_SHIM_LOG_PINNED) ? (UINTN)Seq
         : ITS_SHIM_LOG_PINNED + (UINTN)((Seq - ITS_SHIM_LOG_PINNED) % (ITS_SHIM_LOG_SIZE - ITS_SHIM_LOG_PINNED));
}

#define READ_SYSREG(Name)  ({ UINT64 _V; __asm__ volatile ("mrs %0, " #Name : "=r" (_V)); _V; })
#define WRITE_SYSREG(Name, Value) \
  __asm__ volatile ("msr " #Name ", %0" : : "r" ((UINT64)(Value)) : "memory")

//
// Normal 内存上（EL2 MMU 开启）的原子操作辅助函数，不使用 LSE，也不使用编译器的
// outline atomics（固件中不可用）。
//
STATIC inline
UINT64
ItsShimAtomicAdd (
  IN UINT64  *Value,
  IN UINT64  Add
  )
{
  UINT64  Old;
  UINT64  New;
  UINT32  Fail;

  __asm__ volatile (
    "1: ldxr    %0, [%3]\n"
    "   add     %1, %0, %4\n"
    "   stxr    %w2, %1, [%3]\n"
    "   cbnz    %w2, 1b\n"
    : "=&r" (Old), "=&r" (New), "=&r" (Fail)
    : "r" (Value), "r" (Add)
    : "memory"
    );
  return Old;
}

/**
  当 *Value 小于 New 时，将其提高到 New。
**/
STATIC inline
VOID
ItsShimAtomicMax (
  IN UINT64  *Value,
  IN UINT64  New
  )
{
  UINT64  Old;
  UINT32  Fail;

  __asm__ volatile (
    "1: ldxr    %0, [%2]\n"
    "   cmp     %0, %3\n"
    "   b.hs    2f\n"
    "   stxr    %w1, %3, [%2]\n"
    "   cbnz    %w1, 1b\n"
    "2:\n"
    : "=&r" (Old), "=&r" (Fail)
    : "r" (Value), "r" (New)
    : "memory", "cc"
    );
}

STATIC inline
UINT32
ItsShimAtomicExchange32 (
  IN UINT32  *Value,
  IN UINT32  New
  )
{
  UINT32  Old;
  UINT32  Fail;

  __asm__ volatile (
    "1: ldaxr   %w0, [%2]\n"
    "   stlxr   %w1, %w3, [%2]\n"
    "   cbnz    %w1, 1b\n"
    : "=&r" (Old), "=&r" (Fail)
    : "r" (Value), "r" (New)
    : "memory"
    );
  return Old;
}

//
// ItsShimInstall.c
//

/**
  由 MPIDR 求核的序号；MPIDR 不合法时返回 ITS_SHIM_MAX_CPUS。
**/
UINTN
ItsShimCpuIndex (
  IN UINT64  Mpidr
  );

/**
  设置调用核的 EL2 寄存器，stage 1 MMU 除外。
**/
VOID
ItsShimInitCpu (
  IN UINTN  CpuIndex
  );

/**
  在 stage 2 中把固件卷设为只读、不可执行（ITS_SHIM_HVC_PROTECT_FIRMWARE）。
  第二次调用时不执行任何操作。
**/
VOID
ItsShimProtectFirmware (
  VOID
  );

/**
  由副核入口代码在 PSCI 启动或唤醒的核上调用，此时 EL2 MMU 已开启，栈已设置。

  @param[in]  CpuIndex  该核。
  @param[in]  Kind      ITS_SHIM_ENTRY_CPU_ON 或 ITS_SHIM_ENTRY_RESUME。

  @return  OS 要求该核继续执行的入口与 context ID（两个 UINT64）；返回 NULL 时
           使该核停驻。
**/
UINT64 *
ItsShimSecondaryMain (
  IN UINTN  CpuIndex,
  IN UINTN  Kind
  );

//
// ItsShimTrap.c
//

/**
  处理来自 EL1 或 EL0 的同步异常。
**/
VOID
ItsShimHandleLower (
  IN OUT ITS_SHIM_FRAME  *Frame
  );

/**
  记录意外的异常并复位系统（PSCI SYSTEM_RESET）；该记录在热复位后保留。
  不返回。
**/
VOID
ItsShimPanic (
  IN ITS_SHIM_FRAME  *Frame,
  IN UINTN           Reason
  );

/**
  判断 [Base, Base + Size) 是否与决不能交给 GIC 的内存重叠：TF-A、OP-TEE、
  垫片内存或固件卷。
**/
BOOLEAN
ItsShimInFirmware (
  IN UINT64  Base,
  IN UINT64  Size
  );

/**
  向事件日志加入一条记录。
**/
VOID
ItsShimLog (
  IN UINT64  Type,
  IN UINT64  Arg0,
  IN UINT64  Arg1,
  IN UINT64  Arg2
  );

//
// AArch64/ItsShimVectors.S
//
extern UINT8  ItsShimVectors[];

/**
  代替 OS 所请求入口的 PSCI 入口：CPU_ON 的入口，以及挂起调用的入口。
**/
VOID
ItsShimCpuOnEntry (
  VOID
  );

VOID
ItsShimResumeEntry (
  VOID
  );

/**
  开启 EL2 MMU，然后在 EL1 从返回地址继续执行，使用当前的栈，MMU 与数据缓存关闭。

  @param[in]  StackTop  调用核的 EL2 栈。
  @param[in]  El1Vbar   EL1 使用的异常向量。
  @param[in]  Sctlr     垫片之前的 SCTLR_EL2；保留其 I 位。
**/
VOID
ItsShimLaunchPrimary (
  IN UINTN  StackTop,
  IN UINTN  El1Vbar,
  IN UINTN  Sctlr
  );

/**
  以 Regs 中的 X0-X17 发出 SMC，再把返回的 X0-X17 存回 Regs。
**/
VOID
ItsShimSmcForward (
  IN OUT UINT64  *Regs
  );

#endif // __ASSEMBLER__

#endif // ITS_SHIM_INTERNAL_H_
