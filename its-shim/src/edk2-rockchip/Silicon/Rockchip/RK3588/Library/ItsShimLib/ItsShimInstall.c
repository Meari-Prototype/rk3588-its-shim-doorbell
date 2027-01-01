/** @file
 *
 *  RK3588 GIC-600 ITS 的 EL2 垫片：安装。
 *
 *  本文件的代码在 SEC 中、启动核上、MMU 关闭时运行，因此这里写入的内容都直接
 *  进入 DRAM。不使用全局变量：SEC 映像原地执行。
 *
 *  Copyright (c) 2026, Meari
 *
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 **/

#include <PiPei.h>
#include <Library/BaseVariableLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/PcdLib.h>
#include <Library/RkAtagsLib.h>

#include "ItsShimInternal.h"

//
// 转换表描述符，VMSAv8-64 4 KB 粒度（Arm ARM D8.3）。
//
#define PT_TYPE_MASK   0x3ULL
#define PT_TYPE_BLOCK  0x1ULL
#define PT_TYPE_TABLE  0x3ULL
#define PT_ADDR_MASK   0x0000FFFFFFFFF000ULL

//
// EL2 stage 1 块/页属性：AF（位 10），SH = Inner Shareable（位 9:8 = 11），
// AP[1] = 1（位 6，在 EL2 转换体制中为 RES1），AttrIndx（位 4:2）为
// ITS_SHIM_MAIR_EL2 中的索引。Normal WB 可执行；Device 置位 XN（位 54）。
//
#define EL2_NORMAL_BLOCK  0x749ULL
#define EL2_NORMAL_PAGE   0x74BULL
#define EL2_DEVICE_BLOCK  (BIT54 | 0x445ULL)
#define EL2_DEVICE_PAGE   (BIT54 | 0x447ULL)

//
// Stage 2 块/页属性（Arm ARM D8.5）：AF（位 10），SH = Inner Shareable（位 9:8），
// S2AP（位 7:6），MemAttr（位 5:2）= 1111，即 Normal Inner/Outer WB。当
// HCR_EL2.FWB = 0 时，stage 1 属性与这些属性组合，取较弱者。因此，stage 2 的
// Normal WB 不改变 OS 设置的属性。
//   RW：S2AP = 11。
//   RO：S2AP = 01，XN[1:0]（位 54:53）= 10，对 EL1/EL0 不可执行。
//
#define S2_NORMAL_BLOCK  0x7FDULL
#define S2_NORMAL_PAGE   0x7FFULL
#define S2_RO_PAGE       (BIT54 | 0x77FULL)

#define MMIO_LOW_BASE  0xF0000000ULL
#define MMIO_LOW_END   0x100000000ULL
#define DRAM_MAX_END   0x900000000ULL

#define S2_L2HI_BASE   0xC0000000ULL
#define GIC_L3_BASE    (FixedPcdGet64 (PcdGicDistributorBase) & ~(UINT64)(SIZE_2MB - 1))
#define SHIM_L3_BASE   ((UINT64)ITS_SHIM_BASE & ~(UINT64)(SIZE_2MB - 1))

//
// 垫片截获的页必须全部位于其第 3 级页表覆盖的 2 MB 内
// （STATIC_ASSERT 需要常量：这些 PCD 为固定值）。
//
STATIC_ASSERT (
  (FixedPcdGet64 (PcdGicDistributorBase) & ~(UINT64)(SIZE_2MB - 1)) >= S2_L2HI_BASE,
  "GIC below the stage 2 level 2 table"
  );
STATIC_ASSERT (
  RK3588_GIC_ITS0_BASE - (FixedPcdGet64 (PcdGicDistributorBase) & ~(UINT64)(SIZE_2MB - 1)) < SIZE_2MB,
  "ITS0 outside the GIC level 3 table"
  );
STATIC_ASSERT (
  RK3588_GIC_ITS1_BASE - (FixedPcdGet64 (PcdGicDistributorBase) & ~(UINT64)(SIZE_2MB - 1)) < SIZE_2MB,
  "ITS1 outside the GIC level 3 table"
  );
STATIC_ASSERT (
  FixedPcdGet64 (PcdGicRedistributorsBase) + FixedPcdGet32 (PcdCoreCount) * GICR_STRIDE -
  (FixedPcdGet64 (PcdGicDistributorBase) & ~(UINT64)(SIZE_2MB - 1)) <= SIZE_2MB,
  "Redistributors outside the GIC level 3 table"
  );
STATIC_ASSERT (FixedPcdGet32 (PcdCoreCount) <= ITS_SHIM_MAX_CPUS, "too many cores");

typedef struct {
  UINT64    Next;
  UINT64    End;
} PT_POOL;

STATIC
VOID
FillRange (
  IN UINT64  Base,
  IN UINT64  Size,
  IN UINT64  Value
  )
{
  volatile UINT64  *Ptr;
  UINTN            Index;

  Ptr = (volatile UINT64 *)(UINTN)Base;
  for (Index = 0; Index < Size / sizeof (UINT64); Index++) {
    Ptr[Index] = Value;
  }
}

STATIC
VOID
CopyRange (
  IN UINT64  Destination,
  IN UINT64  Source,
  IN UINT64  Size
  )
{
  volatile UINT64  *Dst;
  volatile UINT64  *Src;
  UINTN            Index;

  Dst = (volatile UINT64 *)(UINTN)Destination;
  Src = (volatile UINT64 *)(UINTN)Source;
  for (Index = 0; Index < Size / sizeof (UINT64); Index++) {
    Dst[Index] = Src[Index];
  }
}

STATIC
volatile UINT64 *
PtAlloc (
  IN OUT PT_POOL  *Pool
  )
{
  UINT64  Page;

  if (Pool->Next >= Pool->End) {
    return NULL;
  }

  Page        = Pool->Next;
  Pool->Next += SIZE_4KB;
  FillRange (Page, SIZE_4KB, 0);
  return (volatile UINT64 *)(UINTN)Page;
}

/**
  在 4 KB 粒度页表的第 Level 级（1 到 3）映射 [Start, End)，尽量使用最大的块。
  当 BlockAttr = PageAttr = 0 时，改为取消该范围的映射（无效描述符），并按需
  拆分块。
**/
STATIC
BOOLEAN
PtMap (
  IN OUT PT_POOL          *Pool,
  IN     volatile UINT64  *Table,
  IN     UINTN            Level,
  IN     UINT64           Start,
  IN     UINT64           End,
  IN     UINT64           BlockAttr,
  IN     UINT64           PageAttr
  )
{
  UINTN            Shift;
  UINT64           Size;
  UINT64           Next;
  UINT64           Stop;
  UINT64           Entry;
  UINTN            Index;
  UINTN            Sub;
  volatile UINT64  *SubTable;

  Shift = 12 + 9 * (3 - Level);
  Size  = 1ULL << Shift;

  while (Start < End) {
    Index = (UINTN)((Start >> Shift) & 511);
    Next  = (Start & ~(Size - 1)) + Size;
    Stop  = (End < Next) ? End : Next;
    Entry = Table[Index];

    if (Level == 3) {
      Table[Index] = (PageAttr != 0) ? (Start | PageAttr) : 0;
    } else if (((Start & (Size - 1)) == 0) && (Stop == Next) &&
               ((Entry & PT_TYPE_MASK) != PT_TYPE_TABLE))
    {
      Table[Index] = (BlockAttr != 0) ? (Start | BlockAttr) : 0;
    } else {
      if ((Entry & PT_TYPE_MASK) == PT_TYPE_TABLE) {
        SubTable = (volatile UINT64 *)(UINTN)(Entry & PT_ADDR_MASK);
      } else {
        SubTable = PtAlloc (Pool);
        if (SubTable == NULL) {
          return FALSE;
        }

        if ((Entry & PT_TYPE_MASK) == PT_TYPE_BLOCK) {
          //
          // 拆分现有的块并保留其属性；在第 3 级，描述符类型变为"页"（0b11）。
          //
          for (Sub = 0; Sub < 512; Sub++) {
            SubTable[Sub] = ((Entry & PT_ADDR_MASK & ~(Size - 1)) + ((UINT64)Sub << (Shift - 9))) |
                            (Entry & ~PT_ADDR_MASK) | ((Level + 1 == 3) ? PT_TYPE_TABLE : 0);
          }
        }

        Table[Index] = (UINT64)(UINTN)SubTable | PT_TYPE_TABLE;
      }

      if (!PtMap (Pool, SubTable, Level + 1, Start, Stop, BlockAttr, PageAttr)) {
        return FALSE;
      }
    }

    Start = Stop;
  }

  return TRUE;
}

/**
  从 DDR_MEM ATAG 复制 DRAM 区段，检查与 Rk3588Mem.c 中的
  AddSystemRamFromAtags() 相同：当该函数拒绝该 ATAG 时，内存图取自
  PcdSystemMemorySize。垫片必须确切知道哪些内存是 DRAM，因此此时不安装。
**/
STATIC
BOOLEAN
GetDramBanks (
  OUT ITS_SHIM_STATE  *State
  )
{
  RKATAG_DDR_MEM  *DdrMem;
  UINT32          Bank;
  UINT64          Start;
  UINT64          End;
  UINT64          PrevEnd;

  DdrMem = RkAtagsGetDdrMem ();
  if ((DdrMem == NULL) || (DdrMem->Count == 0) || (DdrMem->Count > RK3588_MAX_DRAM_BANKS)) {
    return FALSE;
  }

  PrevEnd = 0;
  for (Bank = 0; Bank < DdrMem->Count; Bank++) {
    Start = DdrMem->Bank[Bank];
    End   = Start + DdrMem->Bank[Bank + DdrMem->Count];
    if ((End <= Start) || (Start < PrevEnd) || (((Start | End) & (SIZE_4KB - 1)) != 0) ||
        ((Start < MMIO_LOW_END) && (End > MMIO_LOW_BASE)) || (End > DRAM_MAX_END))
    {
      return FALSE;
    }

    State->Bank[Bank][0] = Start;
    State->Bank[Bank][1] = End;
    PrevEnd              = End;
  }

  if ((State->Bank[0][0] != 0) || (State->Bank[0][1] <= ITS_SHIM_OPTEE_END)) {
    return FALSE;
  }

  State->BankCount = DdrMem->Count;
  return TRUE;
}

/**
  EL2 stage 1：DRAM（TF-A 与 OP-TEE 除外）映射为 Normal WB，低 MMIO 窗口映射为
  Device。其他地址均不映射，因此不会被推测访问。每个核 8 KB 栈槽的低 4 KB
  不映射：栈溢出时触发异常，而不会覆盖下方的内容。
**/
STATIC
BOOLEAN
BuildEl2Tables (
  IN ITS_SHIM_STATE  *State
  )
{
  PT_POOL          Pool;
  volatile UINT64  *Root;
  UINTN            Bank;
  UINTN            Cpu;
  UINT64           Start;
  UINT64           End;
  UINT64           Guard;

  Pool.Next = ITS_SHIM_BASE + ITS_SHIM_PT_OFFSET;
  Pool.End  = Pool.Next + ITS_SHIM_PT_PAGES * SIZE_4KB;

  Root = PtAlloc (&Pool);
  if ((Root == NULL) || ((UINTN)Root != ITS_SHIM_EL2_TTBR)) {
    return FALSE;
  }

  for (Bank = 0; Bank < State->BankCount; Bank++) {
    Start = MAX (State->Bank[Bank][0], ITS_SHIM_FIRMWARE_END);
    End   = State->Bank[Bank][1];
    if ((Start < ITS_SHIM_OPTEE_END) && (End > ITS_SHIM_OPTEE_BASE)) {
      if ((Start < ITS_SHIM_OPTEE_BASE) &&
          !PtMap (&Pool, Root, 1, Start, ITS_SHIM_OPTEE_BASE, EL2_NORMAL_BLOCK, EL2_NORMAL_PAGE))
      {
        return FALSE;
      }

      Start = ITS_SHIM_OPTEE_END;
    }

    if ((Start < End) &&
        !PtMap (&Pool, Root, 1, Start, End, EL2_NORMAL_BLOCK, EL2_NORMAL_PAGE))
    {
      return FALSE;
    }
  }

  if (!PtMap (&Pool, Root, 1, MMIO_LOW_BASE, MMIO_LOW_END, EL2_DEVICE_BLOCK, EL2_DEVICE_PAGE)) {
    return FALSE;
  }

  for (Cpu = 0; Cpu < ITS_SHIM_MAX_CPUS; Cpu++) {
    Guard = ITS_SHIM_STACK_BASE + (Cpu << ITS_SHIM_STACK_SHIFT);
    if (!PtMap (&Pool, Root, 1, Guard, Guard + ITS_SHIM_STACK_GUARD, 0, 0)) {
      return FALSE;
    }
  }

  return TRUE;
}

/**
  Stage 2：整个 40 位 IPA 空间的恒等映射，例外如下：
  - ITS 控制寄存器与 Redistributor RD_base 寄存器所在的 4 KB 页：不映射，使 EL1
    的访问产生陷入；
  - 垫片内存：只读、不可执行，使 OS 或固件的误写触发中止，而不会破坏垫片
    （统计与日志仍可读取）；
  - 固件卷：按页映射，ExitBootServices 之前可读写
    （ITS_SHIM_HVC_PROTECT_FIRMWARE）。
**/
STATIC
VOID
BuildStage2Tables (
  VOID
  )
{
  volatile UINT64  *L1;
  volatile UINT64  *L2Hi;
  volatile UINT64  *L3Gic;
  volatile UINT64  *L2Lo;
  volatile UINT64  *L3Shim;
  volatile UINT64  *L3Fv;
  UINTN            Index;
  UINTN            Block;
  UINTN            Cpu;
  UINT64           Page;

  L1     = (volatile UINT64 *)(UINTN)(ITS_SHIM_BASE + ITS_SHIM_S2_L1_OFFSET);
  L2Hi   = (volatile UINT64 *)(UINTN)(ITS_SHIM_BASE + ITS_SHIM_S2_L2HI_OFFSET);
  L3Gic  = (volatile UINT64 *)(UINTN)(ITS_SHIM_BASE + ITS_SHIM_S2_L3GIC_OFFSET);
  L2Lo   = (volatile UINT64 *)(UINTN)(ITS_SHIM_BASE + ITS_SHIM_S2_L2LO_OFFSET);
  L3Shim = (volatile UINT64 *)(UINTN)(ITS_SHIM_BASE + ITS_SHIM_S2_L3SHIM_OFFSET);

  for (Index = 0; Index < 1024; Index++) {
    L1[Index] = ((UINT64)Index << 30) | S2_NORMAL_BLOCK;
  }

  for (Index = 0; Index < 512; Index++) {
    L2Hi[Index] = (S2_L2HI_BASE + ((UINT64)Index << 21)) | S2_NORMAL_BLOCK;
    L2Lo[Index] = ((UINT64)Index << 21) | S2_NORMAL_BLOCK;
    L3Gic[Index]  = (GIC_L3_BASE + ((UINT64)Index << 12)) | S2_NORMAL_PAGE;
    L3Shim[Index] = (SHIM_L3_BASE + ((UINT64)Index << 12)) | S2_NORMAL_PAGE;
  }

  L3Gic[(RK3588_GIC_ITS0_BASE - GIC_L3_BASE) >> 12] = 0;
  L3Gic[(RK3588_GIC_ITS1_BASE - GIC_L3_BASE) >> 12] = 0;
  for (Cpu = 0; Cpu < FixedPcdGet32 (PcdCoreCount); Cpu++) {
    L3Gic[(FixedPcdGet64 (PcdGicRedistributorsBase) + Cpu * GICR_STRIDE - GIC_L3_BASE) >> 12] = 0;
  }

  for (Page = ITS_SHIM_BASE; Page < ITS_SHIM_BASE + ITS_SHIM_SIZE; Page += SIZE_4KB) {
    L3Shim[(Page - SHIM_L3_BASE) >> 12] = Page | S2_RO_PAGE;
  }

  //
  // 固件卷：映射与其所替换的 2 MB 块相同，但按 4 KB 页映射。stage 2 投入使用后，
  // 拆分块需要 break-before-make，修改权限则不需要。因此，
  // ITS_SHIM_HVC_PROTECT_FIRMWARE 之后仅修改权限即可把固件卷设为只读。
  //
  for (Block = 0; Block < ITS_SHIM_FV_L3_COUNT; Block++) {
    L3Fv = (volatile UINT64 *)(UINTN)(ITS_SHIM_BASE + ITS_SHIM_S2_L3FV_OFFSET + Block * SIZE_4KB);
    for (Index = 0; Index < 512; Index++) {
      L3Fv[Index] = (ITS_SHIM_FV_L3_BASE + Block * SIZE_2MB + ((UINT64)Index << 12)) | S2_NORMAL_PAGE;
    }

    L2Lo[(ITS_SHIM_FV_L3_BASE + Block * SIZE_2MB) >> 21] = (UINT64)(UINTN)L3Fv | PT_TYPE_TABLE;
  }

  L2Hi[(GIC_L3_BASE - S2_L2HI_BASE) >> 21] = (ITS_SHIM_BASE + ITS_SHIM_S2_L3GIC_OFFSET) | PT_TYPE_TABLE;
  L2Lo[SHIM_L3_BASE >> 21]                 = (ITS_SHIM_BASE + ITS_SHIM_S2_L3SHIM_OFFSET) | PT_TYPE_TABLE;
  L1[S2_L2HI_BASE >> 30]                   = (ITS_SHIM_BASE + ITS_SHIM_S2_L2HI_OFFSET) | PT_TYPE_TABLE;
  L1[0]                                    = (ITS_SHIM_BASE + ITS_SHIM_S2_L2LO_OFFSET) | PT_TYPE_TABLE;
}

/**
  把固件卷设为对 EL1 与 EL0 只读、不可执行。

  ExitBootServices 之前，固件在 EL1 从固件卷运行（SEC 原地执行）。之后，EL1
  不再需要固件卷；设为只读后，OS 无法修改从固件卷运行的垫片 EL2 代码。仅修改
  有效 stage 2 页描述符的访问权限，无需 break-before-make（Arm ARM D8.17.2，
  规则 RWHZWS：修改内存类型、共享性、可缓存性、输出地址或块大小时才需要）。
  新描述符对所有核的页表遍历可见，旧描述符的 TLB 条目被移除。

  另一个核上正在进行的存储，在广播 TLBI 与 DSB 之后仍可能经旧的可写转换完成
  （Cortex-A76 勘误 4193800，Cortex-A55 勘误 2441007）。ExitBootServices 时没有
  其他核在运行（UEFI 不启动副核，OS 尚未启动副核），但两份勘误通告作为规避
  给出的额外 TLBI VALE1IS, XZR 与 DSB ISH 仍然执行。
**/
VOID
ItsShimProtectFirmware (
  VOID
  )
{
  ITS_SHIM_STATE   *State;
  volatile UINT64  *L3Fv;
  UINT64           Page;

  State = ITS_SHIM_STATE_PTR;
  if (ItsShimAtomicExchange32 (&State->FvProtected, 1) != 0) {
    return;
  }

  L3Fv = (volatile UINT64 *)(UINTN)(ITS_SHIM_BASE + ITS_SHIM_S2_L3FV_OFFSET);
  for (Page = ITS_SHIM_FV_BASE; Page < ITS_SHIM_FV_END; Page += SIZE_4KB) {
    L3Fv[(Page - ITS_SHIM_FV_L3_BASE) >> 12] = Page | S2_RO_PAGE;
  }

  __asm__ volatile (
    "dsb  ishst\n"
    "tlbi vmalls12e1is\n"
    "dsb  ish\n"
    "tlbi vale1is, xzr\n"
    "dsb  ish\n"
    "isb\n"
    : : : "memory"
    );
  ItsShimLog (ITS_SHIM_LOG_PROTECT, ITS_SHIM_FV_BASE, ITS_SHIM_FV_END - ITS_SHIM_FV_BASE, 0);
}

/**
  读取模拟所需的 GIC 参数。
**/
STATIC
BOOLEAN
ProbeGic (
  OUT ITS_SHIM_STATE  *State
  )
{
  UINT64  Typer;
  UINTN   Index;
  UINTN   N;

  Typer             = *(volatile UINT32 *)(UINTN)(FixedPcdGet64 (PcdGicDistributorBase) + GICD_TYPER);
  State->GicdIdBits = (UINT32)((Typer >> 19) & 0x1F) + 1;

  State->Its[0].Base = RK3588_GIC_ITS0_BASE;
  State->Its[1].Base = RK3588_GIC_ITS1_BASE;
  for (Index = 0; Index < ITS_SHIM_NUM_ITS; Index++) {
    Typer = *(volatile UINT64 *)(UINTN)(State->Its[Index].Base + GITS_TYPER);
    if ((Typer & BIT0) == 0) {
      // GITS_TYPER.Physical = 0：不支持物理 LPI，不是已知的 ITS。
      return FALSE;
    }

    State->Its[Index].IttEntrySize = (UINT32)((Typer >> 4) & 0xF) + 1;
    State->Its[Index].EventIdBits  = (UINT32)((Typer >> 8) & 0x1F) + 1;

    //
    // GIC-600 仅实现 GITS_BASER0 与 GITS_BASER1（TRM 100336 Table 4-35），其余偏移
    // 为保留偏移（对其访问会在 GICT 记录 0 中记为 SYN_ACE_BAD）。这两个寄存器的
    // Type 字段（只读）表示其是否已实现（Type 不为 0）。
    //
    for (N = 0; N < ITS_SHIM_GIC600_BASERS; N++) {
      if (((*(volatile UINT64 *)(UINTN)(State->Its[Index].Base + GITS_BASER0 + N * 8) >> 56) & 7) != 0) {
        State->Its[Index].BaserPresent |= (UINT32)(1U << N);
      }
    }
  }

  //
  // Direct LPI 寄存器（GICR_SETLPIR、GICR_CLRLPIR、GICR_INVLPIR、GICR_INVALLR、
  // GICR_SYNCR）仅在 GICR_TYPER.DirectLPI = 1 时存在（TRM 100336 Table 4-21 注 s；
  // IHI 0069G，GICR_TYPER）。RK3588 上为 0（GICR_TYPER 0x21）。
  //
  State->DirectLpi = ((*(volatile UINT64 *)(UINTN)(FixedPcdGet64 (PcdGicRedistributorsBase) + GICR_TYPER) &
                       GICR_TYPER_DIRECT_LPI) != 0);

  //
  // GICT 页（RAS 错误记录）：除非 GICD_SAC.GICTNS 为 1，其寄存器仅允许 Secure 软件
  // 访问（TRM 100336 4.8）；ID 寄存器不受此限制。否则，假定从 Non-secure 侧读取
  // 记录个数 GICT_ERRIDR.NUM（Table 4-55：10 到 16，从不为 0）时得到 0（TRM 未写明
  // 这种读取的返回值），使用该页的功能随即关闭。RK3588 上这些记录可读。
  //
  if (*(volatile UINT32 *)(UINTN)(FixedPcdGet64 (PcdGicDistributorBase) + ITS_SHIM_GICT_OFFSET + GICT_PIDR2) != 0) {
    State->GictRecords = *(volatile UINT32 *)(UINTN)(FixedPcdGet64 (PcdGicDistributorBase) +
                                                     ITS_SHIM_GICT_OFFSET + GICT_ERRIDR) & 0xFFFF;
    State->GictRecords = MIN (State->GictRecords, GICT_RECORDS_MAX);
  }

  State->GictAccessible = (State->GictRecords != 0);
  return TRUE;
}

/**
  安装期间向日志添加一条事件：此时仅一个核运行且 MMU 关闭，因此直接写入
  （ItsShimLog() 使用原子操作，原子操作要求 Normal 内存）。
**/
STATIC
VOID
InstallLog (
  IN OUT ITS_SHIM_STATE  *State,
  IN     UINT64          Type,
  IN     UINT64          Arg0,
  IN     UINT64          Arg1,
  IN     UINT64          Arg2
  )
{
  ITS_SHIM_LOG  *Entry;

  Entry         = &State->Log[ItsShimLogSlot (State->LogHead++)];
  Entry->Arg[0] = Arg0;
  Entry->Arg[1] = Arg1;
  Entry->Arg[2] = Arg2;
  Entry->Type   = Type;
}

/**
  检查并记录 OS 接管 GIC 时 GIC 所处的状态。

  当某个 ITS 已使能，或某个 Redistributor 已使能 LPI 时，GIC 在复位后保留了
  之前某个 OS 的状态：其各表的基址寄存器已无法修改（GICv3 架构，12.11 与 12.19）。
  因此，垫片无法接管，不安装。

  OS 可能在使能 ITS 之前不写 GITS_CWRITER（Windows 即如此）。当 ITS 关闭而
  GITS_CWRITER 残留非零值时，ITS 会执行队列中到该位置为止的任何内容。因此，
  此时将其清零。写 GITS_CBASER 会清零 GITS_CREADR。

  @param[in,out]  State  垫片状态。

  @retval TRUE   OS 可以接管 GIC。
  @retval FALSE  某个 ITS 或 Redistributor 仍处于使能状态。
**/
STATIC
BOOLEAN
HandOverGic (
  IN OUT ITS_SHIM_STATE  *State
  )
{
  UINT64   Base;
  UINT32   Ctlr;
  UINT64   Cwriter;
  UINT64   Creadr;
  UINT64   Reg;
  UINT32   Valid;
  BOOLEAN  Cleared;
  BOOLEAN  Free;
  UINTN    Index;
  UINTN    N;

  Free = TRUE;
  for (Index = 0; Index < ITS_SHIM_NUM_ITS; Index++) {
    Base    = State->Its[Index].Base;
    Ctlr    = *(volatile UINT32 *)(UINTN)(Base + GITS_CTLR);
    Cwriter = *(volatile UINT64 *)(UINTN)(Base + GITS_CWRITER);
    Creadr  = *(volatile UINT64 *)(UINTN)(Base + GITS_CREADR);
    Cleared = ((Ctlr & GITS_CTLR_ENABLED) == 0) && (Cwriter != 0);
    if (Cleared) {
      *(volatile UINT64 *)(UINTN)(Base + GITS_CWRITER) = 0;
    }

    if ((Ctlr & GITS_CTLR_ENABLED) == 0) {
      //
      // Windows 接管 ITS 时要求 GITS_CBASER 与每个 GITS_BASERn 均无效。此前阶段
      // 留下的有效表在此处设为无效，此时 ITS 处于关闭状态（这些寄存器此时可写）。
      //
      Valid = 0;
      Reg   = *(volatile UINT64 *)(UINTN)(Base + GITS_CBASER);
      if ((Reg & BIT63) != 0) {
        *(volatile UINT64 *)(UINTN)(Base + GITS_CBASER) = Reg & ~BIT63;
        Valid |= BIT0;
      }

      for (N = 0; N < ITS_SHIM_GIC600_BASERS; N++) {
        Reg = *(volatile UINT64 *)(UINTN)(Base + GITS_BASER0 + N * 8);
        if ((Reg & BIT63) != 0) {
          *(volatile UINT64 *)(UINTN)(Base + GITS_BASER0 + N * 8) = Reg & ~BIT63;
          Valid |= (UINT32)(BIT1 << N);
        }
      }

      if (Valid != 0) {
        InstallLog (State, ITS_SHIM_LOG_ITS_VALID, Index, *(volatile UINT64 *)(UINTN)(Base + GITS_CBASER), Valid);
      }
    }

    if ((Ctlr & BIT0) != 0) {
      Free = FALSE;
    }

    InstallLog (
      State,
      ITS_SHIM_LOG_ITS_HANDOVER,
      Index | ((UINT64)Ctlr << 8) | ((UINT64)Cleared << 63),
      Cwriter,
      Creadr
      );
  }

  for (Index = 0; Index < FixedPcdGet32 (PcdCoreCount); Index++) {
    Ctlr = *(volatile UINT32 *)(UINTN)(FixedPcdGet64 (PcdGicRedistributorsBase) + Index * GICR_STRIDE + GICR_CTLR);
    if ((Ctlr & BIT0) != 0) {
      Free = FALSE;
    }
  }

  return Free;
}

/**
  MMU 关闭时按地址执行数据缓存维护。写垫片内存之前，先清理并作废，使此前阶段
  留下的脏行之后无法覆盖写入的内容；写入之后，作废这块内存，使缓存开启后看到的
  是 DRAM 中的副本。
**/
STATIC
VOID
CacheMaintainRange (
  IN UINT64   Base,
  IN UINT64   Size,
  IN BOOLEAN  Clean
  )
{
  UINT64  Line;
  UINT64  Addr;

  Line = 4ULL << ((READ_SYSREG (ctr_el0) >> 16) & 0xF);    // CTR_EL0.DminLine
  for (Addr = Base & ~(Line - 1); Addr < Base + Size; Addr += Line) {
    if (Clean) {
      __asm__ volatile ("dc civac, %0" : : "r" (Addr) : "memory");
    } else {
      __asm__ volatile ("dc ivac, %0" : : "r" (Addr) : "memory");
    }
  }

  __asm__ volatile ("dsb sy" : : : "memory");
}

/**
  判断当前异常级别（SEC 中为 EL2，垫片之下为 EL1）的 stage 1 MMU 是否开启。
**/
STATIC
BOOLEAN
MmuIsOn (
  VOID
  )
{
  return ((READ_SYSREG (CurrentEL) >> 2) == 2) ? ((READ_SYSREG (sctlr_el2) & BIT0) != 0)
                                               : ((READ_SYSREG (sctlr_el1) & BIT0) != 0);
}

/**
  为 ItsShimPublishHob() 留下垫片未安装的原因：在垫片内存开头写入一条
  ITS_SHIM_OFF_RECORD（TakeOverShimMemory() 已清空这块内存）。与本文件其他
  代码相同，在 MMU 关闭时运行。
**/
STATIC
VOID
LeaveStatus (
  IN UINT32  Status,
  IN UINT32  Mode,
  IN UINT64  Detail
  )
{
  volatile ITS_SHIM_OFF_RECORD  *Record;

  Record                  = (volatile ITS_SHIM_OFF_RECORD *)(UINTN)ITS_SHIM_BASE;
  Record->Status.Version  = ITS_SHIM_VERSION;
  Record->Status.Status   = Status;
  Record->Status.Mode     = Mode;
  Record->Status.Reserved = 0;
  Record->Status.Detail   = Detail;
  Record->Signature       = ITS_SHIM_SIGNATURE_OFF;
  CacheMaintainRange (ITS_SHIM_BASE, sizeof (ITS_SHIM_OFF_RECORD), FALSE);
}

STATIC
UINT8
ItsShimModeRead (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Value;
  UINTN       Size;

  Value  = 0;
  Size   = sizeof (Value);
  Status = BaseGetVariable (
             L"ItsShimMode",
             &gRK3588DxeFormSetGuid,
             NULL,
             &Size,
             &Value
             );
  return (!EFI_ERROR (Status) && (Size == sizeof (Value))) ? Value : 0;
}

/**
  在垫片内存写入其他内容之前，处理此前某次启动留在其中的内容。其中没有仍在
  使用的内容：垫片不会在复位后保留，且本函数在安装之前运行一次。

  - 上一次启动中运行过的垫片的状态（热复位，DRAM 保留）：其统计与日志复制到
    "上一次启动"区。
  - 因 panic 而跳过垫片的启动所留下的标记："上一次启动"区已为该 panic 保留了
    一次启动，现在清空。
  - 其他任何内容：清空"上一次启动"区。

  当前区在每种情况下都被清空，因此此前启动留下的签名不会使本次启动看似运行在
  垫片之下。

  @return  当上一次启动以垫片 panic 结束时返回 TRUE。
**/
STATIC
BOOLEAN
TakeOverShimMemory (
  VOID
  )
{
  ITS_SHIM_STATE  *State;
  ITS_SHIM_STATE  *Prev;
  BOOLEAN         Panicked;

  State = ITS_SHIM_STATE_PTR;
  Prev  = (ITS_SHIM_STATE *)(UINTN)(ITS_SHIM_BASE + ITS_SHIM_PREV_OFFSET);

  CacheMaintainRange (ITS_SHIM_BASE, ITS_SHIM_SIZE, TRUE);

  if ((State->Signature == ITS_SHIM_SIGNATURE) && (State->Version == ITS_SHIM_VERSION)) {
    CopyRange (ITS_SHIM_BASE + ITS_SHIM_PREV_OFFSET, ITS_SHIM_BASE, ITS_SHIM_PREV_SIZE);
  } else {
    FillRange (ITS_SHIM_BASE + ITS_SHIM_PREV_OFFSET, ITS_SHIM_PREV_SIZE, 0);
  }

  FillRange (ITS_SHIM_BASE, ITS_SHIM_PREV_OFFSET, 0);
  FillRange (ITS_SHIM_BASE + ITS_SHIM_PREV_OFFSET + ITS_SHIM_PREV_SIZE,
             ITS_SHIM_SIZE - ITS_SHIM_PREV_OFFSET - ITS_SHIM_PREV_SIZE, 0);

  Panicked = (Prev->Signature == ITS_SHIM_SIGNATURE) && (Prev->Panic != 0);
  CacheMaintainRange (ITS_SHIM_BASE, ITS_SHIM_SIZE, FALSE);
  return Panicked;
}

UINTN
ItsShimCpuIndex (
  IN UINT64  Mpidr
  )
{
  UINTN  Index;

  //
  // RK3588：Aff1 为核的序号，Aff0/Aff2/Aff3 为 0（DynamIQ 中 Cortex-A55/A76 的
  // MPIDR_EL1，MT = 1，与 MADT 和 mRk3588InfoTable 一致）。
  //
  if ((Mpidr & 0xFF00FF00FFULL) != 0) {
    return ITS_SHIM_MAX_CPUS;
  }

  Index = (UINTN)((Mpidr >> 8) & 0xFF);
  if ((Index >= ITS_SHIM_MAX_CPUS) || (Index >= FixedPcdGet32 (PcdCoreCount))) {
    return ITS_SHIM_MAX_CPUS;
  }

  return Index;
}

VOID
ItsShimInitCpu (
  IN UINTN  CpuIndex
  )
{
  //
  // TPIDR_EL2：本核异常栈（用于在 EL2 处理的异常）的栈顶。
  //
  WRITE_SYSREG (tpidr_el2, ITS_SHIM_ESTACK_BASE + ((CpuIndex + 1) << ITS_SHIM_ESTACK_SHIFT));
  WRITE_SYSREG (vbar_el2, (UINT64)(UINTN)ItsShimVectors);
  WRITE_SYSREG (vpidr_el2, READ_SYSREG (midr_el1));
  WRITE_SYSREG (vmpidr_el2, READ_SYSREG (mpidr_el1));
  WRITE_SYSREG (cnthctl_el2, 0x3);                        // EL1PCTEN | EL1PCEN：计时器访问不产生陷入
  WRITE_SYSREG (cntvoff_el2, 0);
  //
  // MDCR_EL2：HPMN = PMCR_EL0.N（EL1 保留全部事件计数器）；E2PB = 0b11（性能分析
  // 缓冲区归 EL1 所有：仅在实现了 SPE 的 Cortex-A76 上有意义；在 Cortex-A55 上为 RES0）。
  //
  WRITE_SYSREG (mdcr_el2, (3ULL << 12) | ((READ_SYSREG (pmcr_el0) >> 11) & 0x1F));
  WRITE_SYSREG (cptr_el2, 0x33FF);                        // 仅 RES1 位：FP/SIMD/SVE 访问不产生陷入
  WRITE_SYSREG (hstr_el2, 0);
  WRITE_SYSREG (S3_4_C12_C9_5, 0xF);                      // ICC_SRE_EL2：SRE、DFB、DIB、Enable（EL1 可以使用 SRE）
  WRITE_SYSREG (S3_4_C12_C11_0, 0);                       // ICH_HCR_EL2：不使用虚拟中断
  WRITE_SYSREG (vtcr_el2, ITS_SHIM_VTCR_EL2);
  WRITE_SYSREG (vttbr_el2, ITS_SHIM_BASE + ITS_SHIM_S2_L1_OFFSET);   // VMID 0
  WRITE_SYSREG (hcr_el2, ITS_SHIM_HCR_EL2);
  __asm__ volatile ("isb" : : : "memory");

  //
  // EL1&0 的 TLB 条目由汇编代码在 ERET 到 EL1 之前作废，此时 SCTLR_EL1 也已取得
  // 最终值：从中间状态缓存的条目（推测执行的 AT，Cortex-A55 勘误 1530923）不会
  // 保留到 EL1。
  //
}

UINT64 *
ItsShimSecondaryMain (
  IN UINTN  CpuIndex,
  IN UINTN  Kind
  )
{
  ITS_SHIM_STATE  *State;
  ITS_SHIM_CPU    *Cpu;
  BOOLEAN         BigEndian;

  State = ITS_SHIM_STATE_PTR;
  if (ItsShimCpuIndex (READ_SYSREG (mpidr_el1)) != CpuIndex) {
    ItsShimPanic (NULL, ITS_SHIM_PANIC_ENTRY);
  }

  ItsShimInitCpu (CpuIndex);
  Cpu = &State->Cpu[CpuIndex];

  //
  // 先从槽位取出入口，再释放槽位：OnPending 清零后，对本核的下一次 CPU_ON 随时
  // 可能填写该槽位。
  //
  if (Kind == ITS_SHIM_ENTRY_CPU_ON) {
    //
    // 把这个入口交给 TF-A 的 CPU_ON 一直占用槽位，直到此处。槽位未被占用时，
    // OnEntry 是过期的值：TF-A 因其他原因把核送到这里（例如某个挂起的核的热启动
    // 入口被 CPU_ON 覆盖，见 HandleSmc()），不得从该入口进入 OS。
    //
    if (Cpu->OnPending == 0) {
      ItsShimPanic (NULL, ITS_SHIM_PANIC_STRAY_ON);
    }

    Cpu->LaunchEntry   = Cpu->OnEntry;
    Cpu->LaunchContext = Cpu->OnContext;
    BigEndian          = Cpu->OnBigEndian != 0;
    ItsShimAtomicExchange32 (&Cpu->OnPending, 0);
  } else {
    Cpu->LaunchEntry   = Cpu->ResumeEntry;
    Cpu->LaunchContext = Cpu->ResumeContext;
    BigEndian          = Cpu->ResumeBigEndian != 0;
  }

  Cpu->Entries++;
  ItsShimAtomicAdd (&State->CpuEntries, 1);
  if (Cpu->LaunchEntry == 0) {
    //
    // CPU_ON 总有入口（HandleSmc() 拒绝 0）；挂起调用在待机状态下可能不提供入口，
    // 待机状态从 SMC 返回，不会进入这里。
    //
    ItsShimPanic (NULL, ITS_SHIM_PANIC_NO_ENTRY);
  }

  //
  // EL1 开始执行时 MMU 与缓存关闭，字节序与调用者相同（DEN0022F.b 6.4.3）。
  //
  WRITE_SYSREG (sctlr_el1, ITS_SHIM_SCTLR_EL1 | (BigEndian ? SCTLR_EE : 0));
  return &Cpu->LaunchEntry;
}

BOOLEAN
EFIAPI
ItsShimIsActive (
  VOID
  )
{
  return ((READ_SYSREG (CurrentEL) >> 2) == 1) &&
         (*(volatile UINT64 *)(UINTN)ITS_SHIM_BASE == ITS_SHIM_SIGNATURE);
}

BOOLEAN
EFIAPI
ItsShimMemoryInUse (
  VOID
  )
{
  return ItsShimIsActive () ||
         (*(volatile UINT64 *)(UINTN)ITS_SHIM_BASE == ITS_SHIM_SIGNATURE_SKIPPED);
}

VOID
EFIAPI
ItsShimPublishHob (
  VOID
  )
{
  ITS_SHIM_HOB_DATA    Data;
  ITS_SHIM_STATE       *Prev;
  ITS_SHIM_OFF_RECORD  *Off;

  if (GetFirstGuidHob (&gRK3588ItsShimHobGuid) != NULL) {
    return;
  }

  Data.Flags           = 0;
  Data.Version         = ITS_SHIM_VERSION;
  Data.Panic           = 0;
  Data.PanicEsr        = 0;
  Data.PanicElr        = 0;
  Data.PanicFar        = 0;
  Data.PanicCpu        = 0;
  Data.Status.Version  = ITS_SHIM_VERSION;
  Data.Status.Status   = ITS_SHIM_STATUS_NOT_RUN;
  Data.Status.Mode     = ITS_SHIM_STATUS_MODE_UNREAD;
  Data.Status.Reserved = 0;
  Data.Status.Detail   = 0;

  Off = (ITS_SHIM_OFF_RECORD *)(UINTN)ITS_SHIM_BASE;
  if (MmuIsOn ()) {
    //
    // 本函数在 SEC 开启 MMU 之前运行（Rk3588Mem.c），因此 MMU 在进入 SEC 时即已
    // 开启，ItsShimInstall() 未访问垫片内存即返回；垫片内存中可能是任意内容。
    //
    Data.Status.Status = ITS_SHIM_STATUS_MMU_ON;
  } else if (ItsShimIsActive ()) {
    Data.Flags         = ITS_SHIM_HOB_ACTIVE;
    Data.Status.Status = ITS_SHIM_STATUS_ACTIVE;
    Data.Status.Mode   = (UINT32)ITS_SHIM_STATE_PTR->Mode;
  } else if (*(volatile UINT64 *)(UINTN)ITS_SHIM_BASE == ITS_SHIM_SIGNATURE_SKIPPED) {
    Prev               = (ITS_SHIM_STATE *)(UINTN)(ITS_SHIM_BASE + ITS_SHIM_PREV_OFFSET);
    Data.Flags         = ITS_SHIM_HOB_SKIPPED;
    Data.Panic         = Prev->Panic;
    Data.PanicEsr      = Prev->PanicEsr;
    Data.PanicElr      = Prev->PanicElr;
    Data.PanicFar      = Prev->PanicFar;
    Data.PanicCpu      = Prev->PanicCpu;
    Data.Status.Status = ITS_SHIM_STATUS_PANIC_SKIP;
  } else if ((Off->Signature == ITS_SHIM_SIGNATURE_OFF) && (Off->Status.Version == ITS_SHIM_VERSION)) {
    Data.Status = Off->Status;
    //
    // 读取后清除：这块内存即将成为空闲内存。之后某次启动若未执行到写入自身记录
    // 的步骤，不得报告这条记录。
    //
    *(volatile UINT64 *)(UINTN)ITS_SHIM_BASE = 0;
    CacheMaintainRange (ITS_SHIM_BASE, sizeof (UINT64), FALSE);
  }

  BuildGuidDataHob (&gRK3588ItsShimHobGuid, &Data, sizeof (Data));
}

VOID
EFIAPI
ItsShimInstall (
  VOID
  )
{
  ITS_SHIM_STATE  *State;
  UINTN           Cpu;
  UINT64          El1Vbar;
  UINT64          Sctlr;
  UINT64          Vectors;
  UINT8           Mode;
  BOOLEAN         Panicked;
  UINT32          Failed;

  State = ITS_SHIM_STATE_PTR;

  //
  // 以下各步均直接写 DRAM，因此仅在 MMU 关闭时执行（无论 TF-A 以哪个异常级别进入
  // SEC，SEC 都在 MMU 关闭时运行）。MMU 已开启时不写入任何内容，状态也不写入：
  // ItsShimPublishHob() 会自行检测到 MMU 已开启。
  //
  if (MmuIsOn ()) {
    DEBUG ((DEBUG_ERROR, "ItsShim: MMU on, not installed\n"));
    return;
  }

  Panicked = TakeOverShimMemory ();
  if (Panicked) {
    //
    // 上一次启动以垫片 panic 结束（ItsShimPanic() 复位了系统）。本次启动不运行
    // 垫片，使每次都发生的 panic 不会让开发板陷入复位循环；本次启动保留这块内存，
    // 以便读取记录。这一步不取决于 ItsShimMode："仅下次启动"已由发生 panic 的
    // 那次启动恢复为关闭，但记录仍须报告。
    //
    DEBUG ((DEBUG_ERROR, "ItsShim: the previous boot ended in a shim panic, skipped for this boot\n"));
    State->Version   = ITS_SHIM_VERSION;
    State->Signature = ITS_SHIM_SIGNATURE_SKIPPED;
    CacheMaintainRange (ITS_SHIM_BASE, SIZE_4KB, FALSE);
    return;
  }

  Mode = ItsShimModeRead ();
  if (!ITS_SHIM_MODE_ENABLES (Mode)) {
    if (Mode != 0) {
      DEBUG ((DEBUG_ERROR, "ItsShim: invalid ItsShimMode 0x%x, not installed\n", Mode));
    }

    LeaveStatus ((Mode == 0) ? ITS_SHIM_STATUS_DISABLED : ITS_SHIM_STATUS_INVALID_MODE, Mode, 0);
    return;
  }

  if ((READ_SYSREG (CurrentEL) >> 2) != 2) {
    DEBUG ((DEBUG_ERROR, "ItsShim: not entered at EL2, not installed\n"));
    LeaveStatus (ITS_SHIM_STATUS_NOT_EL2, Mode, READ_SYSREG (CurrentEL) >> 2);
    return;
  }

  Cpu = ItsShimCpuIndex (READ_SYSREG (mpidr_el1));
  if (Cpu >= ITS_SHIM_MAX_CPUS) {
    DEBUG ((DEBUG_ERROR, "ItsShim: unexpected MPIDR_EL1 0x%lx, not installed\n", READ_SYSREG (mpidr_el1)));
    LeaveStatus (ITS_SHIM_STATUS_UNKNOWN_CPU, Mode, READ_SYSREG (mpidr_el1));
    return;
  }

  //
  // EL2 代码在固件卷中原地执行，内存图始终预留固件卷（Rk3588Mem.c，"UEFI FV"）。
  //
  Vectors = (UINT64)(UINTN)ItsShimVectors;
  if ((Vectors < FixedPcdGet64 (PcdFvBaseAddress)) ||
      (Vectors >= FixedPcdGet64 (PcdFvBaseAddress) + FixedPcdGet32 (PcdFvSize)))
  {
    DEBUG ((DEBUG_ERROR, "ItsShim: code outside the firmware volume, not installed\n"));
    LeaveStatus (ITS_SHIM_STATUS_CODE_OUTSIDE, Mode, Vectors);
    return;
  }

  Failed = ITS_SHIM_STATUS_ACTIVE;
  if (!GetDramBanks (State)) {
    Failed = ITS_SHIM_STATUS_DRAM_BANKS;
  } else if (!ProbeGic (State)) {
    Failed = ITS_SHIM_STATUS_GIC_PROBE;
  } else if (!BuildEl2Tables (State)) {
    Failed = ITS_SHIM_STATUS_EL2_TABLES;
  } else if (!HandOverGic (State)) {
    DEBUG ((DEBUG_ERROR, "ItsShim: the GIC still has an ITS or LPIs enabled\n"));
    Failed = ITS_SHIM_STATUS_GIC_IN_USE;
  }

  if (Failed != ITS_SHIM_STATUS_ACTIVE) {
    DEBUG ((DEBUG_ERROR, "ItsShim: setup failed (status %u), not installed\n", Failed));
    FillRange (ITS_SHIM_BASE, ITS_SHIM_PREV_OFFSET, 0);
    CacheMaintainRange (ITS_SHIM_BASE, ITS_SHIM_PREV_OFFSET, FALSE);
    LeaveStatus (Failed, Mode, 0);
    return;
  }

  BuildStage2Tables ();
  FillRange (ITS_SHIM_STACK_BASE, ITS_SHIM_MAX_CPUS << ITS_SHIM_STACK_SHIFT, ITS_SHIM_STACK_FILL);
  FillRange (ITS_SHIM_ESTACK_BASE, ITS_SHIM_MAX_CPUS << ITS_SHIM_ESTACK_SHIFT, ITS_SHIM_STACK_FILL);

  if ((Mode & ITS_SHIM_MODE_PROBE) != 0) {
    UINT64  Gict;
    UINT64  Status;
    UINTN   Record;
    UINT32  Fctlr;

    //
    // 诊断：使两个 ITS 把转换错误与命令错误报告到各自的错误记录中，并先清空全部
    // 记录，使记录中仅出现 OS 引起的错误（这些记录在热复位后是否保留，取决于 GIC
    // 是否保留其状态）。
    //
    Gict = FixedPcdGet64 (PcdGicDistributorBase) + ITS_SHIM_GICT_OFFSET;
    if (State->GictAccessible) {
      for (Record = 0; Record < State->GictRecords; Record++) {
        Status = *(volatile UINT64 *)(UINTN)(Gict + GICT_ERR_STATUS (Record));
        if ((Status & BIT30) != 0) {
          // ERR<n>STATUS.V 与其他状态位为写 1 清零。
          *(volatile UINT64 *)(UINTN)(Gict + GICT_ERR_STATUS (Record)) = Status;
        }
      }
    }

    for (Record = 0; Record < ITS_SHIM_NUM_ITS; Record++) {
      //
      // 向 GITS_FCTLR.SIP（位 0）写 1 会启动一次 ITS 缓存扫描（TRM 100336
      // Table 4-38）：不得把读到的该位写回。
      //
      Fctlr = *(volatile UINT32 *)(UINTN)(State->Its[Record].Base + GITS_FCTLR);
      *(volatile UINT32 *)(UINTN)(State->Its[Record].Base + GITS_FCTLR) =
        (Fctlr & ~GITS_FCTLR_SIP) | GITS_FCTLR_UEE | GITS_FCTLR_CEE;
    }
  }

  InstallLog (
    State,
    ITS_SHIM_LOG_INSTALL,
    *(volatile UINT64 *)(UINTN)(FixedPcdGet64 (PcdGicRedistributorsBase) + GICR_TYPER),
    READ_SYSREG (actlr_el2),
    *(volatile UINT64 *)(UINTN)(RK3588_GIC_ITS0_BASE + GITS_TYPER)
    );

  State->Mode        = Mode;
  State->CounterFreq = READ_SYSREG (cntfrq_el0);
  State->Version     = ITS_SHIM_VERSION;
  State->StateSize   = sizeof (ITS_SHIM_STATE);
  State->Signature   = ITS_SHIM_SIGNATURE;

  CacheMaintainRange (ITS_SHIM_BASE, ITS_SHIM_SIZE, FALSE);

  El1Vbar = READ_SYSREG (vbar_el2);
  Sctlr   = READ_SYSREG (sctlr_el2);
  ItsShimInitCpu (Cpu);
  State->Cpu[Cpu].Entries = 1;
  ItsShimLaunchPrimary (
    ITS_SHIM_STACK_BASE + ((Cpu + 1) << ITS_SHIM_STACK_SHIFT),
    El1Vbar,
    Sctlr
    );

  //
  // 此时已在 EL1。
  //
  DEBUG ((DEBUG_INFO, "ItsShim: installed, running at EL1\n"));
}
