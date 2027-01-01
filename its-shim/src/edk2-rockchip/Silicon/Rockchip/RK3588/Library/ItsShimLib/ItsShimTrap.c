/** @file
 *
 *  RK3588 GIC-600 ITS 的 EL2 垫片：进入 EL2 的异常。
 *
 *  本文件的代码在 EL2 MMU 开启时运行。DRAM 映射为 Normal WB，因此对 OS 内存的
 *  读取与 OS 保持一致；按 VA 的数据缓存维护把 GIC 即将读取的内容写到 DRAM。
 *  中断在 EL2 保持屏蔽（进入异常时置位 PSTATE.DAIF），因此每个处理程序都在发生
 *  陷入的核上一直运行到结束。
 *
 *  Copyright (c) 2026, Meari
 *
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 **/

#include <Base.h>
#include <Library/PcdLib.h>

#include "ItsShimInternal.h"
#include "ItsShimDecode.h"

//
// ESR_EL2 与数据中止的 ISS（Arm ARM DDI 0487 N.a D24.2，ESR_EL2；
// "ISS encoding for an exception from a Data Abort"）。
//
#define ESR_EC_SHIFT      26
#define ESR_EC_UNKNOWN    0x00
#define ESR_EC_HVC32      0x12
#define ESR_EC_HVC64      0x16
#define ESR_EC_SMC64      0x17
#define ESR_EC_IABT_LOW   0x20
#define ESR_EC_IABT_CUR   0x21
#define ESR_EC_DABT_LOW   0x24
#define ESR_EC_DABT_CUR   0x25
#define ESR_IL            BIT25

#define ISS_ISV    BIT24
#define ISS_SSE    BIT21
#define ISS_SF     BIT15
#define ISS_AR     BIT14
#define ISS_FNV    BIT10
#define ISS_CM     BIT8
#define ISS_S1PTW  BIT7
#define ISS_WNR    BIT6

#define DFSC_TYPE_MASK    0x3C
#define DFSC_TRANSLATION  0x04     // 转换异常，位 1:0 为级别
#define DFSC_EXT_ABORT    0x10     // 同步外部中止

#define SPSR_M_MASK     0x1FULL
#define SPSR_M_EL0T     0x00
#define SPSR_M_EL1T     0x04
#define SPSR_M_AARCH32  0x10
#define SPSR_SS         BIT21
#define SPSR_PAN        BIT22
#define SPSR_SSBS       BIT12

//
// ITS 命令，GICv3/v4 架构规范（IHI 0069）5.3。
//
#define ITS_CMD_SYNC  0x05
#define ITS_CMD_MAPD  0x08
#define ITS_CMD_MAPC  0x09
#define ITS_CMD_MAPTI 0x0A
#define ITS_CMD_MAPI  0x0B
#define ITS_CMD_SIZE  32

//
// GITS_CBASER/GITS_BASERn 的可缓存性与共享性字段（InnerCache [61:59]、
// OuterCache [55:53]、Shareability [11:10]），以及 GICR_PROPBASER/GICR_PENDBASER 的
// 对应字段（OuterCache [58:56]、InnerCache [9:7]、Shareability [11:10]）。写入硬件的值为
// Inner Non-cacheable（0b001）、Outer 同 Inner（0b000）、Non-shareable（0b00），即 Linux
// 针对勘误 3588001 设置的值；OS 读回的是自己写入的值。
//
#define ITS_ATTR_MASK  0x38E0000000000C00ULL
#define ITS_ATTR_NC    0x0800000000000000ULL
#define RD_ATTR_MASK   0x0700000000000F80ULL
#define RD_ATTR_NC     0x0000000000000080ULL

#define PA_MASK_4K   0x000FFFFFFFFFF000ULL
#define PA_MASK_64K  0x000FFFFFFFFF0000ULL

//
// GITS_BASERn：地址位于 [47:12]（64 KB 页时 [15:12] 存放 PA[51:48]；此处 PA 为 40 位，
// 因此始终为 0）；[52:48] 为 Entry_Size。
//
#define BASER_PA_MASK  0x0000FFFFFFFFF000ULL

//
// GITS_CWRITER/GITS_CREADR：Offset [19:5]。
//
#define CMDQ_OFFSET_MASK  0xFFFE0ULL

//
// 同步与缓存维护。
//

STATIC
VOID
SpinLock (
  IN UINT32  *Lock
  )
{
  UINT32  Busy;
  UINT32  Fail;

  __asm__ volatile (
    "   sevl\n"
    "1: wfe\n"
    "2: ldaxr   %w0, [%2]\n"
    "   cbnz    %w0, 1b\n"
    "   stxr    %w1, %w3, [%2]\n"
    "   cbnz    %w1, 2b\n"
    : "=&r" (Busy), "=&r" (Fail)
    : "r" (Lock), "r" (1)
    : "memory"
    );
}

STATIC
VOID
SpinUnlock (
  IN UINT32  *Lock
  )
{
  __asm__ volatile ("stlr wzr, [%0]" : : "r" (Lock) : "memory");
}

STATIC
UINT64
AtomicCompareExchange64 (
  IN UINT64  *Value,
  IN UINT64  Expected,
  IN UINT64  New
  )
{
  UINT64  Old;
  UINT32  Fail;

  __asm__ volatile (
    "1: ldaxr   %0, [%2]\n"
    "   cmp     %0, %3\n"
    "   b.ne    2f\n"
    "   stlxr   %w1, %4, [%2]\n"
    "   cbnz    %w1, 1b\n"
    "2:\n"
    : "=&r" (Old), "=&r" (Fail)
    : "r" (Value), "r" (Expected), "r" (New)
    : "memory", "cc"
    );
  return Old;
}

STATIC
UINT64
Counter (
  VOID
  )
{
  __asm__ volatile ("isb" : : : "memory");
  return READ_SYSREG (cntpct_el0);
}

STATIC
UINT64
DcacheLine (
  VOID
  )
{
  return 4ULL << ((READ_SYSREG (ctr_el0) >> 16) & 0xF);    // CTR_EL0.DminLine
}

STATIC
VOID
CacheLines (
  IN UINT64   Lo,
  IN UINT64   Hi,
  IN UINT64   Line,
  IN BOOLEAN  Invalidate
  )
{
  UINT64  Addr;

  for (Addr = Lo & ~(Line - 1); Addr < Hi; Addr += Line) {
    if (Invalidate) {
      __asm__ volatile ("dc civac, %0" : : "r" (Addr) : "memory");
    } else {
      __asm__ volatile ("dc cvac, %0" : : "r" (Addr) : "memory");
    }
  }
}

/**
  对 [Base, Base + Size) 把数据缓存清理（或清理并作废）到一致点。仅处理其中位于
  EL2 已映射 DRAM 中的部分（不处理 TF-A 与 OP-TEE 内存）。

  GIC 仅读取的内存（命令队列、属性表）只需清理：OS 保留自己的副本。GIC 会写入的
  内存（ITT、设备表与集合表、挂起表）须清理并作废：CPU 仍持有的行即使是干净的，
  也会使 OS 之后的读取看不到 GIC 写入的内容；脏行在被换出时会覆盖 GIC 写入的内容。
**/
STATIC
VOID
CacheRange (
  IN UINT64   Base,
  IN UINT64   Size,
  IN BOOLEAN  Invalidate
  )
{
  ITS_SHIM_STATE  *State;
  UINT64          Line;
  UINT64          End;
  UINT64          Lo;
  UINT64          Hi;
  UINTN           Bank;

  State = ITS_SHIM_STATE_PTR;
  End   = Base + Size;
  if ((Size == 0) || (End < Base)) {
    return;
  }

  Line = DcacheLine ();
  for (Bank = 0; Bank < State->BankCount; Bank++) {
    Lo = MAX (Base, MAX (State->Bank[Bank][0], ITS_SHIM_FIRMWARE_END));
    Hi = MIN (End, State->Bank[Bank][1]);
    CacheLines (Lo, MIN (Hi, ITS_SHIM_OPTEE_BASE), Line, Invalidate);
    CacheLines (MAX (Lo, ITS_SHIM_OPTEE_END), Hi, Line, Invalidate);
  }

  __asm__ volatile ("dsb sy" : : : "memory");
}

STATIC
BOOLEAN
IsRam (
  IN UINT64  Base,
  IN UINT64  Size
  )
{
  ITS_SHIM_STATE  *State;
  UINTN           Bank;

  State = ITS_SHIM_STATE_PTR;
  if ((Size == 0) || (Base + Size < Base) ||
      ((Base < ITS_SHIM_OPTEE_END) && (Base + Size > ITS_SHIM_OPTEE_BASE)))
  {
    return FALSE;
  }

  for (Bank = 0; Bank < State->BankCount; Bank++) {
    if ((Base >= MAX (State->Bank[Bank][0], ITS_SHIM_FIRMWARE_END)) && (Base + Size <= State->Bank[Bank][1])) {
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
UINT64
ReadRam64 (
  IN UINT64  Address
  )
{
  return *(volatile UINT64 *)(UINTN)Address;
}

/**
  GIC 作为总线主设备读写其表（并写入其中大部分表：ITT、设备表与集合表、挂起表），
  不经过 stage 2。当 OS 把表放在 TF-A、OP-TEE、垫片内存或固件卷中时，GIC 会代替
  OS 改写安全世界或垫片。因此，垫片从不把这类地址交给 GIC。
**/
BOOLEAN
ItsShimInFirmware (
  IN UINT64  Base,
  IN UINT64  Size
  )
{
  UINT64  End;

  if (Size == 0) {
    return FALSE;
  }

  End = Base + Size;
  if (End < Base) {
    return TRUE;
  }

  return (Base < ITS_SHIM_FIRMWARE_END) ||
         ((Base < ITS_SHIM_OPTEE_END) && (End > ITS_SHIM_OPTEE_BASE)) ||
         ((Base < ITS_SHIM_BASE + ITS_SHIM_SIZE) && (End > ITS_SHIM_BASE)) ||
         ((Base < ITS_SHIM_FV_END) && (End > ITS_SHIM_FV_BASE));
}

/**
  记录 OS 交给 GIC 的、位于固件内存中的表（见 ItsShimInFirmware()）。

  @param[in]  Kind    0 为 ITS 寄存器，1 为 Redistributor 寄存器，2 为 MAPD 的 ITT，
                      3 为 ITS 间接表的二级页。
  @param[in]  Index   ITS 或核的序号。
  @param[in]  Detail  寄存器偏移；MAPD 时为 DeviceID。
**/
STATIC
VOID
LogRefused (
  IN UINTN   Kind,
  IN UINTN   Index,
  IN UINT64  Detail,
  IN UINT64  Base,
  IN UINT64  Size
  )
{
  ItsShimAtomicAdd (&ITS_SHIM_STATE_PTR->Refused, 1);
  ItsShimLog (ITS_SHIM_LOG_REFUSED, Kind | (Index << 8) | (Detail << 16), Base, Size);
}

/**
  把统计写回 DRAM，供不经缓存读取的观察者使用。
**/
STATIC
VOID
PublishStats (
  VOID
  )
{
  UINT64  Line;
  UINT64  Addr;

  Line = DcacheLine ();
  for (Addr = ITS_SHIM_BASE; Addr < ITS_SHIM_BASE + ITS_SHIM_STATS_SIZE; Addr += Line) {
    __asm__ volatile ("dc cvac, %0" : : "r" (Addr) : "memory");
  }

  __asm__ volatile ("dsb sy" : : : "memory");
}

VOID
ItsShimLog (
  IN UINT64  Type,
  IN UINT64  Arg0,
  IN UINT64  Arg1,
  IN UINT64  Arg2
  )
{
  ITS_SHIM_STATE  *State;
  ITS_SHIM_LOG    *Entry;

  State         = ITS_SHIM_STATE_PTR;
  Entry         = &State->Log[ItsShimLogSlot (ItsShimAtomicAdd (&State->LogHead, 1))];
  Entry->Arg[0] = Arg0;
  Entry->Arg[1] = Arg1;
  Entry->Arg[2] = Arg2;
  Entry->Type   = Type;
  __asm__ volatile ("dc cvac, %0\n dsb sy" : : "r" (Entry) : "memory");
}

//
// MMIO 辅助函数。GIC 在 EL2 映射为 Device-nGnRE。
//

STATIC
UINT64
HwRead (
  IN UINT64  Address,
  IN UINTN   Size
  )
{
  switch (Size) {
    case 1:
      return *(volatile UINT8 *)(UINTN)Address;
    case 2:
      return *(volatile UINT16 *)(UINTN)Address;
    case 4:
      return *(volatile UINT32 *)(UINTN)Address;
    default:
      return *(volatile UINT64 *)(UINTN)Address;
  }
}

/**
  写 GIC 寄存器。无论 OS 在自身访问前后使用了何种屏障，DSB 都使 OS 与垫片此前的
  全部写入（包括对 GIC 即将读取的内存的写入）先完成。
**/
STATIC
VOID
HwWrite (
  IN UINT64  Address,
  IN UINT64  Value,
  IN UINTN   Size
  )
{
  __asm__ volatile ("dsb sy" : : : "memory");
  switch (Size) {
    case 1:
      *(volatile UINT8 *)(UINTN)Address = (UINT8)Value;
      break;
    case 2:
      *(volatile UINT16 *)(UINTN)Address = (UINT16)Value;
      break;
    case 4:
      *(volatile UINT32 *)(UINTN)Address = (UINT32)Value;
      break;
    default:
      *(volatile UINT64 *)(UINTN)Address = Value;
      break;
  }
}

STATIC
UINT64
SizeMask (
  IN UINTN  Size
  )
{
  return (Size >= 8) ? MAX_UINT64 : ((1ULL << (Size * 8)) - 1);
}

STATIC
UINT64
SignExtend (
  IN UINT64  Value,
  IN UINTN   Bits
  )
{
  UINT64  Sign;

  if (Bits >= 64) {
    return Value;
  }

  Sign  = 1ULL << (Bits - 1);
  Value = Value & ((1ULL << Bits) - 1);
  return (Value ^ Sign) - Sign;
}

/**
  在 Offset 处写入 Size 字节（4 或 8，见 FindRegister()）之后，OS 看到的 64 位基址
  寄存器的值。
**/
STATIC
UINT64
GuestValue (
  IN UINT64   Register,
  IN UINT64   Shadow,
  IN BOOLEAN  Written,
  IN UINT64   Offset,
  IN UINTN    Size,
  IN UINT64   Value
  )
{
  UINT64  Old;
  UINTN   Shift;
  UINT64  Mask;

  Old   = Written ? Shadow : HwRead (Register, 8);
  Shift = (UINTN)(Offset & 7) * 8;
  Mask  = SizeMask (Size) << Shift;
  return (Old & ~Mask) | ((Value << Shift) & Mask);
}

/**
  写入一个由垫片改写可缓存性与共享性的基址寄存器。Guest（由 GuestValue() 得到）是
  OS 读回的值；写入 GIC 的是改为 Non-cacheable、Non-shareable 属性的 Guest，访问宽度
  与 OS 所用的相同。
**/
STATIC
VOID
MaskedWrite (
  IN     UINT64  Register,
  IN OUT UINT64  *Shadow,
  IN OUT UINT32  *Written,
  IN     UINT32  Bit,
  IN     UINT64  Offset,
  IN     UINTN   Size,
  IN     UINT64  Guest,
  IN     UINT64  AttrMask,
  IN     UINT64  AttrNc
  )
{
  UINT64  Hw;

  *Shadow  = Guest;
  *Written = *Written | Bit;

  Hw = (Guest & ~AttrMask) | AttrNc;
  if (Size == 8) {
    HwWrite (Register, Hw, 8);
  } else {
    HwWrite (Register + (Offset & 4), Hw >> ((Offset & 4) * 8), 4);
  }
}

STATIC
UINT64
MaskedRead (
  IN UINT64   Register,
  IN UINT64   Shadow,
  IN BOOLEAN  Merge,
  IN UINT64   Offset,
  IN UINTN    Size,
  IN UINT64   AttrMask
  )
{
  UINT64  Value;

  Value = HwRead (Register, 8);
  if (Merge) {
    Value = (Value & ~AttrMask) | (Shadow & AttrMask);
  }

  return (Value >> ((Offset & 7) * 8)) & SizeMask (Size);
}

//
// LPI 属性表，由所有 Redistributor 共用：基址 | IdBits 存放在同一个 64 位值中，
// 读取方因此不会看到只更新了一半的值。
//

STATIC
UINT64
PropBase (
  IN UINT64  Prop
  )
{
  return Prop & PA_MASK_4K;
}

STATIC
UINT32
PropIdBits (
  IN UINT64  Prop
  )
{
  return (UINT32)(Prop & 0x3F);
}

STATIC
UINT64
PropSize (
  IN UINT64  Prop
  )
{
  //
  // LPI 从 8192 开始，表中没有低于该值的 INTID 的条目（GICv3 架构规范 5.1.1）。
  //
  return (PropIdBits (Prop) > 13) ? ((1ULL << PropIdBits (Prop)) - 8192) : 0;
}

STATIC
VOID
CleanPropTable (
  VOID
  )
{
  UINT64  Prop;

  Prop = __atomic_load_n (&ITS_SHIM_STATE_PTR->Prop, __ATOMIC_RELAXED);
  if (PropSize (Prop) != 0) {
    CacheRange (PropBase (Prop), PropSize (Prop), FALSE);
  }
}

STATIC
UINT64
PendTableSize (
  VOID
  )
{
  ITS_SHIM_STATE  *State;
  UINT32          Bits;

  State = ITS_SHIM_STATE_PTR;
  Bits  = PropIdBits (State->Prop);
  if (Bits == 0) {
    Bits = State->GicdIdBits;
  }

  return (1ULL << Bits) / 8;
}

//
// ITS。
//

/**
  处理间接 ITS 表（GITS_BASERn.Indirect）中一个有效一级条目所指向的二级页。
  OS 在内存中写入这些条目，不触发陷入。因此，垫片在 ITS 可能使用每个条目之前检查它：
  在该表生效时，以及在使 ITS 遍历该表的命令之前。位于固件内存中的二级页无法像
  寄存器写入那样拒绝：垫片 panic（ITS_SHIM_PANIC_TABLE），在命令到达 ITS 之前复位
  开发板。
**/
STATIC
VOID
SecondLevelPage (
  IN UINT64  PageSize,
  IN UINTN   ItsIndex,
  IN UINT64  L1Entry
  )
{
  UINT64  Page;

  Page = L1Entry & PA_MASK_4K & ~(PageSize - 1);
  if (ItsShimInFirmware (Page, PageSize)) {
    LogRefused (3, ItsIndex, 0, Page, PageSize);
    ItsShimPanic (NULL, ITS_SHIM_PANIC_TABLE);
  }

  CacheRange (Page, PageSize, TRUE);
}

STATIC
VOID
CleanSecondLevel (
  IN ITS_SHIM_TABLE  *Table,
  IN UINTN           ItsIndex,
  IN UINT64          Id
  )
{
  UINT64  PerPage;
  UINT64  L1Entry;
  UINT64  Entry;

  if ((Table->EntrySize == 0) || (Table->PageSize < Table->EntrySize)) {
    return;
  }

  PerPage = Table->PageSize / Table->EntrySize;
  L1Entry = Table->Base + (Id / PerPage) * 8;
  if ((L1Entry + 8 > Table->Base + Table->Size) || !IsRam (L1Entry, 8)) {
    return;
  }

  CacheRange (L1Entry, 8, FALSE);
  Entry = ReadRam64 (L1Entry);
  if ((Entry & BIT63) != 0) {
    SecondLevelPage (Table->PageSize, ItsIndex, Entry);
  }
}

STATIC
VOID
ProcessCommand (
  IN ITS_SHIM_ITS  *Its,
  IN UINTN         ItsIndex,
  IN UINT64        Command
  )
{
  ITS_SHIM_STATE  *State;
  UINT64          Dw0;
  UINT64          Dw1;
  UINT64          Dw2;
  UINT64          Itt;
  UINT64          Bits;
  UINT64          Size;

  State = ITS_SHIM_STATE_PTR;
  if (!IsRam (Command, ITS_CMD_SIZE)) {
    return;
  }

  Dw0 = ReadRam64 (Command);
  Dw1 = ReadRam64 (Command + 8);
  Dw2 = ReadRam64 (Command + 16);
  if ((Dw0 & 0xFF) != ITS_CMD_SYNC) {
    ItsShimLog (ITS_SHIM_LOG_ITS_CMD + ItsIndex, Dw0, Dw1, Dw2);
  }

  switch (Dw0 & 0xFF) {
    case ITS_CMD_MAPD:
      ItsShimAtomicAdd (&State->Mapd, 1);
      if ((Dw2 & BIT63) == 0) {
        break;
      }

      //
      // ITS 写入 ITT 时不窥探缓存：在 ITS 写入之前，去除 OS 留在该处的任何缓存行
      // （例如清零时留下的行）。MAPD 中，DW1 的 Size [4:0] 为 EventID 位数减 1，
      // DW2 的 [51:8] 为 ITT_addr。
      //
      Bits = (Dw1 & 0x1F) + 1;
      if (Bits > Its->EventIdBits) {
        Bits = Its->EventIdBits;
      }

      Itt  = Dw2 & 0x000FFFFFFFFFFF00ULL;
      Size = (1ULL << Bits) * Its->IttEntrySize;
      if (ItsShimInFirmware (Itt, Size)) {
        //
        // 该命令已在队列中，只能以不让 ITS 看到它的方式阻止（见 SecondLevelPage()）。
        //
        LogRefused (2, ItsIndex, Dw0 >> 32, Itt, Size);
        ItsShimPanic (NULL, ITS_SHIM_PANIC_TABLE);
      }

      CacheRange (Itt, Size, TRUE);
      if (Its->DeviceTable.Valid && Its->DeviceTable.Indirect) {
        CleanSecondLevel (&Its->DeviceTable, ItsIndex, Dw0 >> 32);
      }

      ItsShimLog (ITS_SHIM_LOG_MAPD, ItsIndex | ((Dw0 >> 32) << 8), Itt, Size);
      break;

    case ITS_CMD_MAPTI:
    case ITS_CMD_MAPI:
      if (((State->Mode & ITS_SHIM_MODE_PROBE) != 0) && (Its->ProbeState == 0)) {
        Its->ProbeDevice = (UINT32)(Dw0 >> 32);
        Its->ProbeEvent  = (UINT32)Dw1;
        Its->ProbeState  = 1;
      }

      break;

    case ITS_CMD_MAPC:
      if (Its->CollectionTable.Valid && Its->CollectionTable.Indirect) {
        CleanSecondLevel (&Its->CollectionTable, ItsIndex, Dw2 & 0xFFFF);
      }

      break;

    default:
      break;
  }
}

STATIC
VOID
CbaserWritten (
  IN ITS_SHIM_ITS  *Its,
  IN UINTN         ItsIndex
  )
{
  //
  // 写 GITS_CBASER 会复位 GITS_CREADR；OS 从偏移 0 重新开始。
  //
  Its->Cwriter = 0;
  if ((Its->Cbaser & BIT63) != 0) {
    CacheRange (Its->Cbaser & PA_MASK_4K, ((Its->Cbaser & 0xFF) + 1) * SIZE_4KB, TRUE);
  }

  ItsShimLog (ITS_SHIM_LOG_ITS_CBASER, ItsIndex, Its->Cbaser, 0);
}

/**
  一个 GITS_CBASER 或 GITS_BASERn 值所描述的内存。实现可以把 GITS_BASERn 的
  Page_Size 设为只读（IHI 0069G，GITS_BASER<n>）；RK3588 的 GIC-600 接受 4 KB
  （Windows）与 64 KB（Linux）两种取值。
**/
STATIC
VOID
ItsTableRange (
  IN  UINT64  Register,
  IN  UINT64  Value,
  OUT UINT64  *Base,
  OUT UINT64  *Size
  )
{
  UINT64  PageSize;

  if (Register == GITS_CBASER) {
    PageSize = SIZE_4KB;
    *Base    = Value & PA_MASK_4K;
  } else {
    switch ((Value >> 8) & 3) {
      case 0:
        PageSize = SIZE_4KB;
        break;
      case 1:
        PageSize = SIZE_16KB;
        break;
      default:
        PageSize = SIZE_64KB;
        break;
    }

    *Base = Value & BASER_PA_MASK & ~(PageSize - 1);
  }

  *Size = ((Value & 0xFF) + 1) * PageSize;
}

/**
  一次 GITS_BASERn 写入已到达硬件。

  @retval FALSE  硬件当前描述的表位于固件内存中（ItsShimInFirmware()）。ItsAccess()
                 按 OS 的页大小检查过，而硬件采用了另一种页大小。垫片已趁 ITS 仍处于
                 关闭状态把该寄存器重新设为无效（ITS 使能时写该寄存器属于
                 UNPREDICTABLE，IHI 0069G GITS_BASER<n>），该写入被拒绝。
**/
STATIC
BOOLEAN
BaserWritten (
  IN ITS_SHIM_ITS  *Its,
  IN UINTN         ItsIndex,
  IN UINTN         N,
  IN UINT64        Guest
  )
{
  UINT64          Hw;
  UINT64          Type;
  UINT64          PageSize;
  UINT64          Base;
  UINT64          Size;
  UINT64          Index;
  UINT64          Entry;
  ITS_SHIM_TABLE  *Table;
  BOOLEAN         Refused;

  //
  // 硬件实际采用的地址、大小、页大小与间接方式。
  //
  Hw   = HwRead (Its->Base + GITS_BASER0 + N * 8, 8);
  Type = (Hw >> 56) & 7;
  ItsTableRange (GITS_BASER0, Hw, &Base, &Size);
  PageSize = Size / ((Hw & 0xFF) + 1);
  Refused  = ((Hw & BIT63) != 0) && ItsShimInFirmware (Base, Size);
  if (Refused) {
    HwWrite (Its->Base + GITS_BASER0 + N * 8, Hw & ~BIT63, 8);
    Its->Baser[N] = Guest & ~BIT63;
    Guest         = Its->Baser[N];
    LogRefused (0, ItsIndex, GITS_BASER0 + N * 8, Base, Size);
  }

  Table = (Type == 1) ? &Its->DeviceTable : ((Type == 4) ? &Its->CollectionTable : NULL);
  if (Table != NULL) {
    Table->Valid     = (Guest & BIT63) != 0;
    Table->Indirect  = (Hw & BIT62) != 0;
    Table->Base      = Base;
    Table->Size      = Size;
    Table->PageSize  = (UINT32)PageSize;
    Table->EntrySize = (UINT32)((Hw >> 48) & 0x1F) + 1;
  }

  //
  // 最多 256 个 64 KB 页（16 MB），间接表最多 2M 个一级条目：每张表仅执行一次，
  // 发生在 OS 设置 ITS 期间。
  //
  if ((Type != 0) && ((Guest & BIT63) != 0)) {
    CacheRange (Base, Size, TRUE);
    if ((Hw & BIT62) != 0) {
      for (Index = 0; Index < Size / 8; Index++) {
        if (!IsRam (Base + Index * 8, 8)) {
          break;
        }

        Entry = ReadRam64 (Base + Index * 8);
        if ((Entry & BIT63) != 0) {
          SecondLevelPage (PageSize, ItsIndex, Entry);
        }
      }
    }
  }

  ItsShimLog (ITS_SHIM_LOG_ITS_BASER, ItsIndex | (N << 8), Guest, Hw);
  return !Refused;
}

/**
  解析队列中的命令 [Old, New)，并在 ITS 可能读取之前把它们清理到 DRAM（ITS 读取
  命令时不窥探缓存）。Old 与 New 为队列中的偏移。

  @retval FALSE  未做任何处理：队列无效，或 Old 或 New 不在队列范围内。
**/
STATIC
BOOLEAN
ForwardCommands (
  IN ITS_SHIM_ITS  *Its,
  IN UINTN         ItsIndex,
  IN UINT64        Old,
  IN UINT64        New
  )
{
  ITS_SHIM_STATE  *State;
  UINT64          Queue;
  UINT64          QueueSize;
  UINT64          Cur;
  UINT64          Count;

  State     = ITS_SHIM_STATE_PTR;
  Queue     = Its->Cbaser & PA_MASK_4K;
  QueueSize = ((Its->Cbaser & 0xFF) + 1) * SIZE_4KB;
  if (((Its->Written & BIT0) == 0) || ((Its->Cbaser & BIT63) == 0) || (Old >= QueueSize) || (New >= QueueSize)) {
    return FALSE;
  }

  Count = 0;
  for (Cur = Old; (Cur != New) && (Count < QueueSize / ITS_CMD_SIZE); Count++) {
    ProcessCommand (Its, ItsIndex, Queue + Cur);
    Cur = (Cur + ITS_CMD_SIZE) % QueueSize;
  }

  ItsShimAtomicAdd (&State->Commands, Count);
  if (New >= Old) {
    CacheRange (Queue + Old, New - Old, FALSE);
  } else {
    CacheRange (Queue + Old, QueueSize - Old, FALSE);
    CacheRange (Queue, New, FALSE);
  }

  return TRUE;
}

STATIC
VOID
CwriterWritten (
  IN ITS_SHIM_ITS  *Its,
  IN UINTN         ItsIndex,
  IN UINT64        Offset,
  IN UINTN         Size,
  IN UINT64        Value
  )
{
  UINT64  New;

  if ((Offset & 4) == 0) {
    New = Value & CMDQ_OFFSET_MASK;
    ForwardCommands (Its, ItsIndex, Its->Cwriter, New);

    //
    // OS 每次修改 LPI 配置之后都会发出一条命令（INV、INVALL、MAPTI 等）。因此，
    // 在此清理属性表，Redistributor 处理该修改之前即可在 DRAM 中看到它。
    //
    CleanPropTable ();

    //
    // 超出队列末尾的偏移属于 CONSTRAINED UNPREDICTABLE（IHI 0069G，GITS_CWRITER）：
    // ITS 要么在写入合法偏移之前不处理命令，要么把它视为一个 UNKNOWN 的合法偏移，
    // 后一种情况下可能执行垫片未清理的命令。垫片保留最后一个合法偏移，OS 写入合法
    // 偏移后，解析从该处继续。
    //
    if (New < ((Its->Cbaser & 0xFF) + 1) * SIZE_4KB) {
      Its->Cwriter = (UINT32)New;
    }
  }

  HwWrite (Its->Base + GITS_CWRITER + (Offset & 4), Value, Size);
}

/**
  OS 正在使能 ITS，ITS 随后执行 GITS_CREADR 与 GITS_CWRITER 之间的命令。写
  GITS_CBASER 会把 GITS_CREADR 设为 0，但不改变 GITS_CWRITER（IHI 0069G，
  GITS_CBASER，第 815 页），而 CbaserWritten() 使解析从 0 重新开始。当 OS 此后未写过
  GITS_CWRITER 时，到该位置为止的命令既未解析也未清理。本函数在此时完成解析与清理。
**/
STATIC
VOID
CatchUp (
  IN ITS_SHIM_ITS  *Its,
  IN UINTN         ItsIndex
  )
{
  UINT64  Hw;

  Hw = HwRead (Its->Base + GITS_CWRITER, 8) & CMDQ_OFFSET_MASK;
  if ((Hw != Its->Cwriter) && ForwardCommands (Its, ItsIndex, Its->Cwriter, Hw)) {
    ItsShimLog (ITS_SHIM_LOG_ITS_CATCHUP, ItsIndex, Its->Cwriter, Hw);
    CleanPropTable ();
    Its->Cwriter = (UINT32)Hw;
  }
}

STATIC
VOID
ProbeTick (
  VOID
  );

/**
  监视 OS 等待 ITS：Windows 轮询 GITS_CREADR 时没有超时。当存在待处理命令而 ITS 在
  ITS_SHIM_STUCK_SECONDS 内没有前进时，把 ITS 停在的那条命令记入日志一次；在诊断
  模式下，另外记录 GIC-600 错误记录与重新读取的命令，然后 panic。当使能的 ITS 在
  ITS_SHIM_STUCK_PANIC_SECONDS 后仍未前进时，无论何种模式都 panic：开发板复位，
  下一次启动不运行垫片并报告原因，而不是让 OS 一直等待。
**/
STATIC
VOID
WatchCreadr (
  IN ITS_SHIM_ITS  *Its,
  IN UINTN         ItsIndex,
  IN UINT64        Creadr
  )
{
  ITS_SHIM_STATE  *State;
  UINT64          Now;
  UINT64          Position;
  UINT64          Command;

  State    = ITS_SHIM_STATE_PTR;
  Position = Creadr & CMDQ_OFFSET_MASK;
  Now      = Counter ();

  SpinLock (&Its->Lock);
  if (Position == Its->Cwriter) {
    Its->WaitSince = 0;
  } else if ((Its->WaitSince == 0) || (Its->WaitCreadr != Position)) {
    Its->WaitCreadr  = Position;
    Its->WaitSince   = Now;
    Its->StuckLogged = 0;
  } else if (!Its->StuckLogged && (Now - Its->WaitSince > ITS_SHIM_STUCK_SECONDS * State->CounterFreq)) {
    Its->StuckLogged = 1;
    Command          = (Its->Cbaser & PA_MASK_4K) + Position;
    ItsShimLog (
      ITS_SHIM_LOG_ITS_STUCK,
      ItsIndex | ((Creadr & 0xFFFFF) << 8) | (HwRead (Its->Base + GITS_CTLR, 4) << 32),
      HwRead (Its->Base + GITS_CWRITER, 8),
      IsRam (Command, 8) ? ReadRam64 (Command) : MAX_UINT64
      );
    if ((State->Mode & ITS_SHIM_MODE_PROBE) != 0) {
      SpinUnlock (&Its->Lock);
      ProbeTick ();                         // 记录 GIC-600 错误记录的当前内容
      if (IsRam (Command, ITS_CMD_SIZE)) {
        //
        // 作废存放该命令的缓存行（32 字节且对齐，因此位于同一行内；开发板随后复位，
        // 不再需要该数据），然后重新读取。当 EL2 的 DC IVAC 只作废、不清理时，读到的
        // 是 DRAM 中的内容，即 ITS 读取的内容。当核先清理脏行时（与 stage 2 下 EL1
        // 执行 DC IVAC 的行为相同，Arm ARM D7.5），读到的是 CPU 的副本，此时 DRAM 中
        // 也是该副本。
        //
        __asm__ volatile ("dc ivac, %0\n dsb sy" : : "r" (Command) : "memory");
        ItsShimLog (ITS_SHIM_LOG_ITS_STUCK_MEM, ReadRam64 (Command), ReadRam64 (Command + 8), ReadRam64 (Command + 16));
      }

      ItsShimPanic (NULL, ITS_SHIM_PANIC_ITS_STUCK);
    }
  } else if (Its->StuckLogged && (Now - Its->WaitSince > ITS_SHIM_STUCK_PANIC_SECONDS * State->CounterFreq) &&
             ((HwRead (Its->Base + GITS_CTLR, 4) & GITS_CTLR_ENABLED) != 0))
  {
    SpinUnlock (&Its->Lock);
    ItsShimPanic (NULL, ITS_SHIM_PANIC_ITS_STUCK);
  }

  SpinUnlock (&Its->Lock);
}

STATIC
BOOLEAN
ItsAccess (
  IN     UINTN    ItsIndex,
  IN     UINT64   Offset,
  IN     BOOLEAN  Write,
  IN     UINTN    Size,
  IN OUT UINT64   *Value
  )
{
  ITS_SHIM_STATE  *State;
  ITS_SHIM_ITS    *Its;
  UINT64          Register;
  UINT64          Guest;
  UINT64          *Shadow;
  UINT64          TableBase;
  UINT64          TableSize;
  UINT32          Bit;
  UINTN           N;

  State    = ITS_SHIM_STATE_PTR;
  Its      = &State->Its[ItsIndex];
  Register = Offset & ~7ULL;

  //
  // GITS_BASERn 仅当已实现时才会到达此处（RegisterAccepted()）。
  //
  if ((Register == GITS_CBASER) || ((Register >= GITS_BASER0) && (Register < GITS_BASER0 + 8 * 8))) {
    if (Register == GITS_CBASER) {
      N      = 0;
      Bit    = BIT0;
      Shadow = &Its->Cbaser;
    } else {
      N      = (UINTN)((Register - GITS_BASER0) / 8);
      Bit    = BIT1 << N;
      Shadow = &Its->Baser[N];
    }

    SpinLock (&Its->Lock);
    if (Write) {
      Guest = GuestValue (Its->Base + Register, *Shadow, (Its->Written & Bit) != 0, Offset, Size, *Value);
      ItsTableRange (Register, Guest, &TableBase, &TableSize);
      if (((Guest & BIT63) != 0) && ItsShimInFirmware (TableBase, TableSize)) {
        LogRefused (0, ItsIndex, Register, TableBase, TableSize);
        SpinUnlock (&Its->Lock);
        return FALSE;
      }

      MaskedWrite (Its->Base + Register, Shadow, &Its->Written, Bit, Offset, Size, Guest, ITS_ATTR_MASK, ITS_ATTR_NC);
      if (Register == GITS_CBASER) {
        CbaserWritten (Its, ItsIndex);
      } else if (!BaserWritten (Its, ItsIndex, N, Guest)) {
        SpinUnlock (&Its->Lock);
        return FALSE;
      }
    } else {
      *Value = MaskedRead (Its->Base + Register, *Shadow, (Its->Written & Bit) != 0, Offset, Size, ITS_ATTR_MASK);
    }

    SpinUnlock (&Its->Lock);
    return TRUE;
  }

  if ((Register == GITS_CWRITER) && Write) {
    SpinLock (&Its->Lock);
    CwriterWritten (Its, ItsIndex, Offset, Size, *Value);
    SpinUnlock (&Its->Lock);
    return TRUE;
  }

  if ((Offset == GITS_CTLR) && Write) {
    SpinLock (&Its->Lock);
    if (((*Value & GITS_CTLR_ENABLED) != 0) && ((HwRead (Its->Base + GITS_CTLR, 4) & GITS_CTLR_ENABLED) == 0)) {
      CatchUp (Its, ItsIndex);
    }

    HwWrite (Its->Base + GITS_CTLR, *Value, 4);
    SpinUnlock (&Its->Lock);
    return TRUE;
  }

  if (Write) {
    HwWrite (Its->Base + Offset, *Value, Size);
  } else {
    *Value = HwRead (Its->Base + Offset, Size);
    if (Offset == GITS_CREADR) {
      //
      // 64 位读（Windows）与对低半部分的 32 位读（Linux，readl_relaxed()）都包含
      // Offset 与 Stalled。
      //
      if (((*Value & BIT0) != 0) && !Its->StallLogged) {
        //
        // ITS 因命令错误而停止（GITS_CREADR.Stalled）。
        //
        Its->StallLogged = 1;
        ItsShimLog (ITS_SHIM_LOG_STALL, ItsIndex, *Value, HwRead (Its->Base + GITS_CWRITER, 8));
      }

      WatchCreadr (Its, ItsIndex, *Value);
    }
  }

  return TRUE;
}

//
// Redistributor。
//

/**
  判断 Redistributor 按这两个 GICR_PROPBASER 与 GICR_PENDBASER 值将使用的 LPI 属性表
  与挂起表是否位于固件内存中（ItsShimInFirmware()），是则记入日志。两张表的大小均由
  GICR_PROPBASER 的 IDbits 决定，且不超过 GICD_TYPER.IDbits（IHI 0069G 5.1.1、
  5.1.2）。
**/
STATIC
BOOLEAN
GicrTablesInFirmware (
  IN UINTN   Cpu,
  IN UINT64  Propbaser,
  IN UINT64  Pendbaser
  )
{
  UINT32  IdBits;
  UINT64  Size;

  IdBits = MIN ((UINT32)(Propbaser & 0x1F) + 1, ITS_SHIM_STATE_PTR->GicdIdBits);
  Size   = (IdBits > 13) ? ((1ULL << IdBits) - 8192) : 0;
  if (ItsShimInFirmware (Propbaser & PA_MASK_4K, Size)) {
    LogRefused (1, Cpu, GICR_PROPBASER, Propbaser & PA_MASK_4K, Size);
    return TRUE;
  }

  Size = (1ULL << IdBits) / 8;
  if (ItsShimInFirmware (Pendbaser & PA_MASK_64K, Size)) {
    LogRefused (1, Cpu, GICR_PENDBASER, Pendbaser & PA_MASK_64K, Size);
    return TRUE;
  }

  return FALSE;
}

STATIC
BOOLEAN
GicrAccess (
  IN     UINTN    Cpu,
  IN     UINT64   Offset,
  IN     BOOLEAN  Write,
  IN     UINTN    Size,
  IN OUT UINT64   *Value
  )
{
  ITS_SHIM_STATE  *State;
  ITS_SHIM_GICR   *Gicr;
  UINT64          RdBase;
  UINT64          Register;
  UINT64          Guest;
  UINT64          *Shadow;
  UINT64          Prop;
  UINT64          Propbaser;
  UINT64          Pendbaser;
  UINT32          Bit;
  UINT32          IdBits;

  State    = ITS_SHIM_STATE_PTR;
  Gicr     = &State->Gicr[Cpu];
  RdBase   = FixedPcdGet64 (PcdGicRedistributorsBase) + Cpu * GICR_STRIDE;
  Register = Offset & ~7ULL;

  if ((Register == GICR_PROPBASER) || (Register == GICR_PENDBASER)) {
    Bit    = (Register == GICR_PROPBASER) ? BIT0 : BIT1;
    Shadow = (Register == GICR_PROPBASER) ? &Gicr->Propbaser : &Gicr->Pendbaser;

    SpinLock (&State->GicrLock);
    if (Write) {
      Guest = GuestValue (RdBase + Register, *Shadow, (Gicr->Written & Bit) != 0, Offset, Size, *Value);

      //
      // 当 GICR_CTLR.EnableLPIs 为 1 时，Redistributor 开始使用这两张表，垫片在该时刻
      // 检查它们（见下文）。此后修改这两张表不受架构支持；当表将位于固件内存中时，
      // 垫片同样拒绝该写入。
      //
      if ((HwRead (RdBase + GICR_CTLR, 4) & GICR_CTLR_ENABLE_LPIS) != 0) {
        Propbaser = (Register == GICR_PROPBASER) ? Guest
                    : (((Gicr->Written & BIT0) != 0) ? Gicr->Propbaser : HwRead (RdBase + GICR_PROPBASER, 8));
        Pendbaser = (Register == GICR_PENDBASER) ? Guest
                    : (((Gicr->Written & BIT1) != 0) ? Gicr->Pendbaser : HwRead (RdBase + GICR_PENDBASER, 8));
        if (GicrTablesInFirmware (Cpu, Propbaser, Pendbaser)) {
          SpinUnlock (&State->GicrLock);
          return FALSE;
        }
      }

      MaskedWrite (RdBase + Register, Shadow, &Gicr->Written, Bit, Offset, Size, Guest, RD_ATTR_MASK, RD_ATTR_NC);
      if (Register == GICR_PROPBASER) {
        //
        // 所有 Redistributor 共用属性表（GICv3 架构规范 6.1.2：OS 必须在所有
        // Redistributor 上设置相同的值）。IDbits [4:0] 为 INTID 位数减 1。
        //
        IdBits = (UINT32)(Guest & 0x1F) + 1;
        if (IdBits > State->GicdIdBits) {
          IdBits = State->GicdIdBits;
        }

        Prop = (Guest & PA_MASK_4K) | IdBits;
        __atomic_store_n (&State->Prop, Prop, __ATOMIC_RELAXED);
        CacheRange (PropBase (Prop), PropSize (Prop), TRUE);
        ItsShimLog (ITS_SHIM_LOG_GICR_PROP, Cpu, Guest, PropSize (Prop));
      } else {
        CacheRange (Guest & PA_MASK_64K, PendTableSize (), TRUE);
        ItsShimLog (ITS_SHIM_LOG_GICR_PEND, Cpu, Guest, PendTableSize ());
      }
    } else {
      *Value = MaskedRead (RdBase + Register, *Shadow, (Gicr->Written & Bit) != 0, Offset, Size, RD_ATTR_MASK);
    }

    SpinUnlock (&State->GicrLock);
    return TRUE;
  }

  if (Write && (Offset == GICR_CTLR) && ((*Value & GICR_CTLR_ENABLE_LPIS) != 0)) {
    //
    // Redistributor 从此时起开始使用这两张表。
    //
    SpinLock (&State->GicrLock);
    Propbaser = ((Gicr->Written & BIT0) != 0) ? Gicr->Propbaser : HwRead (RdBase + GICR_PROPBASER, 8);
    Pendbaser = ((Gicr->Written & BIT1) != 0) ? Gicr->Pendbaser : HwRead (RdBase + GICR_PENDBASER, 8);
    if (GicrTablesInFirmware (Cpu, Propbaser, Pendbaser)) {
      SpinUnlock (&State->GicrLock);
      return FALSE;
    }

    CleanPropTable ();
    if ((Gicr->Written & BIT1) != 0) {
      CacheRange (Gicr->Pendbaser & PA_MASK_64K, PendTableSize (), TRUE);
    }

    SpinUnlock (&State->GicrLock);
    ItsShimLog (ITS_SHIM_LOG_GICR_ENABLE, Cpu, *Value, 0);
  }

  if (Write && ((Register == GICR_INVLPIR) || (Register == GICR_INVALLR))) {
    //
    // Direct LPI 作废使 Redistributor 重新读取属性表（GIC-600 TRM 3.12）。这些寄存器
    // 仅当 GICR_TYPER.DirectLPI = 1 时存在（RegisterAccepted()），RK3588 上不存在。
    //
    CleanPropTable ();
  }

  if (Write) {
    HwWrite (RdBase + Offset, *Value, Size);
  } else {
    *Value = HwRead (RdBase + Offset, Size);
  }

  return TRUE;
}

//
// 被截获页中的寄存器及其宽度：ITS 控制寄存器（GIC-600 TRM 100336 Table 4-35）与
// Redistributor 的 RD_base 寄存器（Table 4-21）。这些页中的其他偏移均为保留偏移。
// 64 位寄存器也接受对任一半的 32 位访问（IHI 0069G 12.1.3）。
//
#define REG_BASER       BIT0   // GITS_BASERn：Type 不为 0 时存在（ITS_SHIM_ITS.BaserPresent）
#define REG_DIRECT_LPI  BIT1   // 仅当 GICR_TYPER.DirectLPI = 1 时存在（Table 4-21，注 s）

typedef struct {
  UINT16    Offset;
  UINT8     Width;
  UINT8     Flags;
} ITS_SHIM_REGISTER;

STATIC CONST ITS_SHIM_REGISTER  mItsRegisters[] = {
  { GITS_CTLR,       4, 0         },
  { GITS_IIDR,       4, 0         },
  { GITS_TYPER,      8, 0         },
  { GITS_FCTLR,      4, 0         },
  { GITS_OPR,        8, 0         },
  { GITS_OPSR,       8, 0         },
  { GITS_CBASER,     8, 0         },
  { GITS_CWRITER,    8, 0         },
  { GITS_CREADR,     8, 0         },
  { GITS_BASER0,     8, REG_BASER },
  { GITS_BASER0 + 8, 8, REG_BASER },
};

STATIC CONST ITS_SHIM_REGISTER  mGicrRegisters[] = {
  { GICR_CTLR,      4, 0              },
  { GICR_IIDR,      4, 0              },
  { GICR_TYPER,     8, 0              },
  { GICR_WAKER,     4, 0              },
  { GICR_FCTLR,     4, 0              },
  { GICR_PWRR,      4, 0              },
  { GICR_CLASS,     4, 0              },
  { GICR_SETLPIR,   8, REG_DIRECT_LPI },
  { GICR_CLRLPIR,   8, REG_DIRECT_LPI },
  { GICR_PROPBASER, 8, 0              },
  { GICR_PENDBASER, 8, 0              },
  { GICR_INVLPIR,   8, REG_DIRECT_LPI },
  { GICR_INVALLR,   8, REG_DIRECT_LPI },
  { GICR_SYNCR,     4, REG_DIRECT_LPI },
};

STATIC_ASSERT (ITS_SHIM_GIC600_BASERS == 2, "mItsRegisters lists GITS_BASER0 and GITS_BASER1");

/**
  判断对被截获页的一次访问交给哪个处理程序。

  @param[in]   Ipa    访问的地址。
  @param[in]   Size   字节数。
  @param[out]  Kind   0 为 ITS，1 为 Redistributor。
  @param[out]  Index  ITS 或核的序号。

  @retval FALSE  不是垫片处理的页，或访问不对齐：不模拟该访问（注入中止，见
                 InjectException()）。
**/
STATIC
BOOLEAN
MmioValid (
  IN  UINT64  Ipa,
  IN  UINTN   Size,
  OUT UINTN   *Kind,
  OUT UINTN   *Index
  )
{
  ITS_SHIM_STATE  *State;
  UINT64          Page;
  UINT64          GicrBase;
  UINTN           Its;

  State = ITS_SHIM_STATE_PTR;
  Page  = Ipa & ~(UINT64)(SIZE_4KB - 1);
  if ((Ipa & (Size - 1)) != 0) {
    return FALSE;
  }

  for (Its = 0; Its < ITS_SHIM_NUM_ITS; Its++) {
    if (Page == State->Its[Its].Base) {
      *Kind  = 0;
      *Index = Its;
      return TRUE;
    }
  }

  GicrBase = FixedPcdGet64 (PcdGicRedistributorsBase);
  if ((Page >= GicrBase) && (((Page - GicrBase) % GICR_STRIDE) == 0) &&
      ((Page - GicrBase) / GICR_STRIDE < FixedPcdGet32 (PcdCoreCount)))
  {
    *Kind  = 1;
    *Index = (UINTN)((Page - GicrBase) / GICR_STRIDE);
    return TRUE;
  }

  return FALSE;
}

/**
  判断 GIC-600 是否接受一次访问：访问的是它具有的寄存器，且宽度为该寄存器的宽度；
  对 64 位寄存器，宽度也可以为 32 位。
**/
STATIC
BOOLEAN
RegisterAccepted (
  IN UINTN   Kind,
  IN UINTN   Index,
  IN UINT64  Offset,
  IN UINTN   Size
  )
{
  ITS_SHIM_STATE           *State;
  CONST ITS_SHIM_REGISTER  *Table;
  UINTN                    Count;
  UINTN                    Entry;
  UINT64                   Width;

  State = ITS_SHIM_STATE_PTR;
  Table = (Kind == 0) ? mItsRegisters : mGicrRegisters;
  Count = (Kind == 0) ? ARRAY_SIZE (mItsRegisters) : ARRAY_SIZE (mGicrRegisters);
  for (Entry = 0; Entry < Count; Entry++) {
    Width = Table[Entry].Width;
    if ((Offset & ~(Width - 1)) != Table[Entry].Offset) {
      continue;
    }

    if ((Size != Width) && !((Width == 8) && (Size == 4))) {
      return FALSE;
    }

    if ((Table[Entry].Flags & REG_BASER) != 0) {
      return (State->Its[Index].BaserPresent & (1U << ((Table[Entry].Offset - GITS_BASER0) / 8))) != 0;
    }

    if ((Table[Entry].Flags & REG_DIRECT_LPI) != 0) {
      return State->DirectLpi != 0;
    }

    return TRUE;
  }

  return FALSE;
}

/**
  按 GIC-600 的方式应答一次 GIC-600 拒绝的访问（保留偏移、它不具有的寄存器，或该
  寄存器不具有的宽度）：读为零、写被忽略；当 GICT_ERR0CTLR.UE = 1 时，以外部中止
  结束（TRM 100336 2.1 与 4.8.2）。访问不转交给 GIC；转交时 GIC 还会把该访问记为
  一条错误（SYN_ACE_BAD）。每次启动的前 ITS_SHIM_REJECTED_RECORDS 次访问连同发出
  访问的指令（ELR_EL2）保存在 State->Rejected 中。

  @retval FALSE  外部中止（InjectException()）。
**/
STATIC
BOOLEAN
RejectedAccess (
  IN     UINTN    Kind,
  IN     UINTN    Index,
  IN     UINT64   Offset,
  IN     BOOLEAN  Write,
  IN     UINTN    Size,
  IN OUT UINT64   *Value
  )
{
  ITS_SHIM_STATE  *State;
  ITS_SHIM_LOG    *Record;
  UINT64          Slot;

  State = ITS_SHIM_STATE_PTR;
  Slot  = ItsShimAtomicAdd (&State->ReservedAccesses, 1);
  if (Slot < ITS_SHIM_REJECTED_RECORDS) {
    Record         = &State->Rejected[Slot];
    Record->Arg[0] = Kind | (Index << 8) | (Offset << 16) | ((UINT64)Size << 32) | ((UINT64)(Write ? 1 : 0) << 40);
    Record->Arg[1] = Write ? *Value : 0;
    Record->Arg[2] = READ_SYSREG (elr_el2);
    Record->Type   = ITS_SHIM_LOG_REJECTED;
    __asm__ volatile ("dc cvac, %0\n dsb sy" : : "r" (Record) : "memory");
  }

  if (State->GictAccessible &&
      ((HwRead (FixedPcdGet64 (PcdGicDistributorBase) + ITS_SHIM_GICT_OFFSET + GICT_ERR_CTLR (0), 8) &
        GICT_ERR_CTLR_UE) != 0))
  {
    return FALSE;
  }

  if (!Write) {
    *Value = 0;
  }

  return TRUE;
}

/**
  模拟对被截获页的一次访问。

  @retval FALSE  不模拟（MmioValid()）。
**/
STATIC
BOOLEAN
MmioAccess (
  IN     UINT64   Ipa,
  IN     BOOLEAN  Write,
  IN     UINTN    Size,
  IN OUT UINT64   *Value
  )
{
  ITS_SHIM_STATE  *State;
  UINTN           Kind;
  UINTN           Index;

  State = ITS_SHIM_STATE_PTR;
  if (!MmioValid (Ipa, Size, &Kind, &Index)) {
    return FALSE;
  }

  ItsShimAtomicAdd (Write ? &State->MmioWrites : &State->MmioReads, 1);
  if (!RegisterAccepted (Kind, Index, Ipa & (SIZE_4KB - 1), Size)) {
    return RejectedAccess (Kind, Index, Ipa & (SIZE_4KB - 1), Write, Size, Value);
  }

  if (Kind == 0) {
    return ItsAccess (Index, Ipa & (SIZE_4KB - 1), Write, Size, Value);
  }

  return GicrAccess (Index, Ipa & (SIZE_4KB - 1), Write, Size, Value);
}

//
// 客户系统寄存器与指令译码，用于硬件未在 ESR 中描述的访问（ISV = 0）：成对访问与
// 带写回的形式。
//

STATIC
BOOLEAN
GuestUsesSpEl1 (
  IN ITS_SHIM_FRAME  *Frame
  )
{
  UINT64  Mode;

  Mode = Frame->Spsr & SPSR_M_MASK;
  return (Mode != SPSR_M_EL0T) && (Mode != SPSR_M_EL1T);
}

STATIC
UINT64
GetReg (
  IN ITS_SHIM_FRAME  *Frame,
  IN UINTN           Reg,
  IN BOOLEAN         IsBase
  )
{
  if (Reg < 31) {
    return Frame->X[Reg];
  }

  if (!IsBase) {
    return 0;                         // XZR
  }

  return GuestUsesSpEl1 (Frame) ? READ_SYSREG (sp_el1) : READ_SYSREG (sp_el0);
}

STATIC
VOID
SetReg (
  IN OUT ITS_SHIM_FRAME  *Frame,
  IN     UINTN           Reg,
  IN     UINT64          Value,
  IN     BOOLEAN         IsBase
  )
{
  if (Reg < 31) {
    Frame->X[Reg] = Value;
  } else if (IsBase) {
    if (GuestUsesSpEl1 (Frame)) {
      WRITE_SYSREG (sp_el1, Value);
    } else {
      WRITE_SYSREG (sp_el0, Value);
    }
  }
}

/**
  判断被截获的访问是否为大端（EL1 看 SCTLR_EL1.EE，EL0 看 E0E）。垫片仅模拟小端访问。
**/
STATIC
BOOLEAN
GuestBigEndian (
  IN ITS_SHIM_FRAME  *Frame
  )
{
  UINT64  Sctlr;

  Sctlr = READ_SYSREG (sctlr_el1);
  if ((Frame->Spsr & SPSR_M_MASK) == SPSR_M_EL0T) {
    return (Sctlr & SCTLR_E0E) != 0;
  }

  return (Sctlr & SCTLR_EE) != 0;
}

STATIC
BOOLEAN
ReadGuestInstruction (
  IN  ITS_SHIM_FRAME  *Frame,
  OUT UINT32          *Instruction
  )
{
  UINT64  SavedPar;
  UINT64  Par;
  UINT64  Pa;

  //
  // 经客户系统的 stage 1 与 stage 2 转换 PC（AT S12E1R/S12E0R，Arm ARM C5.5），
  // 并保留 OS 的 PAR_EL1。
  //
  SavedPar = READ_SYSREG (par_el1);
  if ((Frame->Spsr & SPSR_M_MASK) == SPSR_M_EL0T) {
    __asm__ volatile ("at s12e0r, %0\n isb" : : "r" (Frame->Elr) : "memory");
  } else {
    __asm__ volatile ("at s12e1r, %0\n isb" : : "r" (Frame->Elr) : "memory");
  }

  Par = READ_SYSREG (par_el1);
  WRITE_SYSREG (par_el1, SavedPar);
  if ((Par & BIT0) != 0) {
    return FALSE;
  }

  Pa = (Par & PA_MASK_4K) | (Frame->Elr & (SIZE_4KB - 1));
  if (!IsRam (Pa, 4)) {
    return FALSE;
  }

  *Instruction = *(volatile UINT32 *)(UINTN)Pa;
  return TRUE;
}

STATIC
BOOLEAN
DecodeAndEmulate (
  IN OUT ITS_SHIM_FRAME  *Frame,
  IN     UINT64          Page
  )
{
  ITS_SHIM_STATE   *State;
  ITS_SHIM_ACCESS  Access;
  UINT32           Insn;
  UINT64           Base;
  UINT64           Ea;
  UINT64           Rm;
  UINT64           Value;
  UINT64           Addr;
  UINTN            Count;
  UINTN            Index;
  UINTN            Reg;
  UINTN            Kind;
  UINTN            Target;

  State = ITS_SHIM_STATE_PTR;
  if (((Frame->Spsr & SPSR_M_AARCH32) != 0) || !ReadGuestInstruction (Frame, &Insn) ||
      !ItsShimDecode (Insn, &Access))
  {
    return FALSE;
  }

  Base = GetReg (Frame, Access.Rn, TRUE);
  if (Access.RegOffset) {
    Rm = GetReg (Frame, Access.Rm, FALSE);
    if (Access.Option == 2) {
      Rm = (UINT32)Rm;                // UXTW
    } else if (Access.Option == 6) {
      Rm = SignExtend (Rm, 32);       // SXTW
    }

    Ea = Base + (Rm << Access.Shift);
  } else {
    Ea = (Access.Addressing == ITS_SHIM_ADDR_POST) ? Base : Base + (UINT64)Access.Imm;
  }

  //
  // 指令在陷入之后重新读取：它必须仍是发生陷入的那条指令，即访问 FAR_EL2 所在页的
  // 加载或存储（与 ESR_EL2.WnR 一致）。
  //
  if (((Frame->Esr & ISS_FNV) != 0) || (((Ea ^ Frame->Far) & ~(UINT64)(SIZE_4KB - 1)) != 0) ||
      (Access.Load == ((Frame->Esr & ISS_WNR) != 0)))
  {
    return FALSE;
  }

  //
  // 先检查每一次访问，再执行任何一次，使成对访问不会在第二次访问无法模拟时只完成一半。
  //
  Count = Access.Pair ? 2 : 1;
  for (Index = 0; Index < Count; Index++) {
    Addr = Ea + Index * Access.Size;
    if ((((Addr ^ Ea) & ~(UINT64)(SIZE_4KB - 1)) != 0) ||
        !MmioValid (Page | (Addr & (SIZE_4KB - 1)), Access.Size, &Kind, &Target))
    {
      return FALSE;
    }
  }

  for (Index = 0; Index < Count; Index++) {
    Addr  = Ea + Index * Access.Size;
    Reg   = (Index == 0) ? Access.Rt : Access.Rt2;
    Value = Access.Load ? 0 : GetReg (Frame, Reg, FALSE);
    if (!MmioAccess (Page | (Addr & (SIZE_4KB - 1)), !Access.Load, Access.Size, &Value)) {
      return FALSE;
    }

    if (Access.Load) {
      if (Access.Extend != ITS_SHIM_EXT_NONE) {
        Value = SignExtend (Value, Access.Size * 8);
        if (Access.Extend == ITS_SHIM_EXT_SIGN32) {
          Value &= MAX_UINT32;
        }
      }

      SetReg (Frame, Reg, Value, FALSE);
    }
  }

  if (Access.Addressing != ITS_SHIM_ADDR_OFFSET) {
    SetReg (Frame, Access.Rn, Base + (UINT64)Access.Imm, TRUE);
  }

  ItsShimAtomicAdd (&State->Decoded, 1);
  return TRUE;
}

//
// 异常。
//

/**
  返回到被截获指令之后，如同该指令已执行。陷入时保存的 SPSR_EL2.SS 为 1，与所有首选
  返回地址为该指令本身的同步异常相同，包括 HCR_EL2.TSC 截获的 SMC（Arm ARM
  D2.11.5.1，Table D2-21 及其 Note）。因此清除该位，使在 EL1 单步执行该指令的调试器
  停在下一条指令。
**/
STATIC
VOID
SkipInstruction (
  IN OUT ITS_SHIM_FRAME  *Frame,
  IN     UINTN           Bytes
  )
{
  Frame->Elr  += Bytes;
  Frame->Spsr &= ~SPSR_SS;
}

/**
  使被截获的指令在 EL1 触发同步外部中止（或未定义指令异常，ESR 的 EC 为
  Unknown reason），用于垫片不处理的访问。
  EL1 的异常进入按架构规定的方式完成（Arm ARM D1.10.4）：设置 ELR/SPSR/ESR/FAR_EL1，
  置位 PSTATE.DAIF，进入 EL1h；当 SCTLR_EL1.SPAN = 0 时置位 PAN；SSBS 取自
  SCTLR_EL1.DSSBS。
**/
STATIC
VOID
InjectException (
  IN OUT ITS_SHIM_FRAME  *Frame
  )
{
  ITS_SHIM_STATE  *State;
  UINT64          Ec;
  UINT64          Mode;
  UINT64          Offset;
  UINT64          Esr;
  UINT64          Sctlr;
  BOOLEAN         FromEl1;

  State = ITS_SHIM_STATE_PTR;
  Ec    = (Frame->Esr >> ESR_EC_SHIFT) & 0x3F;
  Mode  = Frame->Spsr & SPSR_M_MASK;

  if ((Mode & SPSR_M_AARCH32) != 0) {
    Offset = 0x600;
  } else if (Mode == SPSR_M_EL0T) {
    Offset = 0x400;
  } else if (Mode == SPSR_M_EL1T) {
    Offset = 0x000;
  } else {
    Offset = 0x200;
  }

  FromEl1 = (Offset == 0x000) || (Offset == 0x200);
  if (Ec == ESR_EC_DABT_LOW) {
    Esr = ((UINT64)(FromEl1 ? ESR_EC_DABT_CUR : ESR_EC_DABT_LOW) << ESR_EC_SHIFT) |
          ESR_IL | (Frame->Esr & ISS_WNR) | DFSC_EXT_ABORT;
  } else if (Ec == ESR_EC_IABT_LOW) {
    Esr = ((UINT64)(FromEl1 ? ESR_EC_IABT_CUR : ESR_EC_IABT_LOW) << ESR_EC_SHIFT) |
          ESR_IL | DFSC_EXT_ABORT;
  } else {
    Esr = ((UINT64)ESR_EC_UNKNOWN << ESR_EC_SHIFT) | ESR_IL;
  }

  Sctlr = READ_SYSREG (sctlr_el1);
  WRITE_SYSREG (esr_el1, Esr);
  WRITE_SYSREG (far_el1, Frame->Far);
  WRITE_SYSREG (elr_el1, Frame->Elr);
  WRITE_SYSREG (spsr_el1, Frame->Spsr);
  Frame->Elr  = READ_SYSREG (vbar_el1) + Offset;
  Frame->Spsr = ITS_SHIM_SPSR_EL1H;
  if ((Sctlr & SCTLR_SPAN) == 0) {
    Frame->Spsr |= SPSR_PAN;
  }

  if ((Sctlr & SCTLR_DSSBS) != 0) {
    Frame->Spsr |= SPSR_SSBS;
  }

  ItsShimAtomicAdd (&State->Injected, 1);
  ItsShimLog (ITS_SHIM_LOG_INJECT, Frame->Esr, Frame->Far, READ_SYSREG (elr_el1));
}

/**
  诊断（ITS_SHIM_MODE_PROBE），在 MMIO 陷入时运行：把变为有效的 GIC-600 错误记录
  记入日志；当 ITS 处理完其命令队列后，经 GITS_OPR 对 OS 在每个 ITS 上映射的第一个
  (DeviceID, EventID) 先做 Trial、再做 Track。
**/
STATIC
VOID
ProbeTick (
  VOID
  )
{
  ITS_SHIM_STATE  *State;
  ITS_SHIM_ITS    *Its;
  UINT64          Gict;
  UINT64          Pending;
  UINT64          Status;
  UINT64          Opsr;
  UINT64          Id;
  UINT64          Request;
  UINT64          Deadline;
  UINTN           Record;
  UINTN           Index;

  State = ITS_SHIM_STATE_PTR;
  if ((State->Mode & ITS_SHIM_MODE_PROBE) == 0) {
    return;
  }

  SpinLock (&State->ProbeLock);
  Gict    = FixedPcdGet64 (PcdGicDistributorBase) + ITS_SHIM_GICT_OFFSET;
  Pending = State->GictAccessible ? HwRead (Gict + GICT_ERRGSR, 8) : 0;
  for (Record = 0; (Record < State->GictRecords) && (Pending != 0); Record++) {
    if ((Pending & (1ULL << Record)) == 0) {
      continue;
    }

    Status = HwRead (Gict + GICT_ERR_STATUS (Record), 8);
    if ((Status & BIT30) == 0) {
      continue;
    }

    if (State->GictErrors < 64) {
      State->GictErrors++;
      ItsShimLog (
        ITS_SHIM_LOG_GICT_ERR,
        Record | ((HwRead (Gict + GICT_ERR_ADDR (Record), 8) & 0xFFFFFFFFFFFFULL) << 8),
        Status,
        HwRead (Gict + GICT_ERR_MISC0 (Record), 8)
        );
      ItsShimLog (ITS_SHIM_LOG_GICT_MISC1, Record, HwRead (Gict + GICT_ERR_MISC1 (Record), 8), 0);
    }

    HwWrite (Gict + GICT_ERR_STATUS (Record), Status, 8);
  }

  for (Index = 0; Index < ITS_SHIM_NUM_ITS; Index++) {
    Its = &State->Its[Index];
    Id  = Index | ((UINT64)Its->ProbeDevice << 8);
    //
    // GITS_OPR（TRM 100336 Table 4-39）：LOCK_TYPE [63:60]、DEVICE_ID [51:32]、
    // EVENT_ID [15:0]。
    //
    Request = (((UINT64)Its->ProbeDevice & 0xFFFFF) << 32) | (Its->ProbeEvent & 0xFFFF);
    if (Its->ProbeState == 1) {
      if (((HwRead (Its->Base + GITS_CREADR, 8) ^ HwRead (Its->Base + GITS_CWRITER, 8)) & CMDQ_OFFSET_MASK) != 0) {
        continue;   // 映射可能尚未生效
      }

      HwWrite (Its->Base + GITS_OPR, (1ULL << 60) | Request, 8);   // Trial
      Deadline = Counter () + State->CounterFreq / 100;            // 10 ms
      do {
        Opsr = HwRead (Its->Base + GITS_OPSR, 8);
      } while (((Opsr & BIT61) != 0) && (Counter () < Deadline));   // GITS_OPSR.REQUEST_IN_PROGRESS (TRM Table 4-40)

      ItsShimLog (ITS_SHIM_LOG_TRIAL, Id, Its->ProbeEvent, Opsr);
      HwWrite (Its->Base + GITS_OPR, Request, 8);                   // Track
      ItsShimLog (ITS_SHIM_LOG_TRACK_ARMED, Id, Its->ProbeEvent, HwRead (Its->Base + GITS_OPSR, 8));
      Its->ProbeState = 2;
    } else if (Its->ProbeState == 2) {
      Opsr = HwRead (Its->Base + GITS_OPSR, 8);
      if ((Opsr & (BIT63 | BIT61)) == BIT63) {
        ItsShimLog (ITS_SHIM_LOG_TRACK_HIT, Id, Its->ProbeEvent, Opsr);
        Its->ProbeState = 3;
      }
    }
  }

  SpinUnlock (&State->ProbeLock);
}

STATIC
VOID
HandleDataAbort (
  IN OUT ITS_SHIM_FRAME  *Frame
  )
{
  UINT64   Iss;
  UINT64   Ipa;
  UINT64   Value;
  UINTN    Size;
  UINTN    Srt;
  BOOLEAN  Write;

  Iss = Frame->Esr & 0x1FFFFFF;
  Ipa = ((Frame->Hpfar & 0xFFFFFFFFFF0ULL) << 8) | (Frame->Far & (SIZE_4KB - 1));

  //
  // 仅模拟被截获页上的 stage 2 转换异常。其他情况（例如写入只读的垫片内存）注入
  // 中止，与没有垫片时访问不存在的内存相同。
  //
  if (((Iss & ISS_S1PTW) != 0) || ((Iss & DFSC_TYPE_MASK) != DFSC_TRANSLATION) || GuestBigEndian (Frame)) {
    InjectException (Frame);
    return;
  }

  ProbeTick ();

  if ((Iss & ISS_CM) != 0) {
    // 对 GIC 页的缓存维护：无需处理。
  } else if ((Iss & ISS_ISV) != 0) {
    Size  = (UINTN)1 << ((Iss >> 22) & 3);
    Srt   = (UINTN)((Iss >> 16) & 0x1F);
    Write = (Iss & ISS_WNR) != 0;
    Value = (Write && (Srt != 31)) ? Frame->X[Srt] : 0;
    if (!MmioAccess (Ipa, Write, Size, &Value)) {
      InjectException (Frame);
      return;
    }

    if (!Write) {
      if ((Iss & ISS_AR) != 0) {
        // load-acquire：使 OS 此后的访问排在本次读取之后。
        __asm__ volatile ("dmb sy" : : : "memory");
      }

      if (Srt != 31) {
        if (((Iss & ISS_SSE) != 0) && (Size < 8)) {
          Value = SignExtend (Value, Size * 8);
        }

        if ((Iss & ISS_SF) == 0) {
          Value &= MAX_UINT32;
        }

        Frame->X[Srt] = Value;
      }
    }
  } else if (!DecodeAndEmulate (Frame, Ipa & ~(UINT64)(SIZE_4KB - 1))) {
    InjectException (Frame);
    return;
  }

  //
  // 仅 16 位 T32 指令（AArch32 EL0）的 ESR.IL 为 0。
  //
  SkipInstruction (Frame, ((Frame->Esr & ESR_IL) != 0) ? 4 : 2);
}

/**
  判断一个 CPU_ON 入口是否可能合法：4 字节对齐，且位于 OS 可以使用的 DRAM 中（不在
  TF-A、OP-TEE、垫片内存或固件卷中）。入口 "known by the implementation to be
  invalid" 时，PSCI 返回 INVALID_ADDRESS（DEN0022F.b 5.6.2）。TF-A 无法做这一判断，
  因为它得到的是垫片的入口；此外，RK3588 的 TF-A 本身不检查任何入口（TF-A v2.15 快照与
  v2.16.0 的 plat/rockchip 中没有 validate_ns_entrypoint）。
**/
STATIC
BOOLEAN
EntryValid (
  IN UINT64  Entry
  )
{
  return ((Entry & 3) == 0) && IsRam (Entry, 4) && !ItsShimInFirmware (Entry, 4);
}

STATIC
VOID
HandleHvc (
  IN OUT ITS_SHIM_FRAME  *Frame
  );

/**
  用 PSCI AFFINITY_INFO（DEN0022F.b 5.1.5，第 34 页；最低亲和级别 0，即该核本身）
  向 TF-A 查询一个核的状态。

  @return  PSCI_AFFINITY_ON、PSCI_AFFINITY_OFF、PSCI_AFFINITY_ON_PENDING，或 PSCI
           错误码。
**/
STATIC
UINT64
CoreState (
  IN UINT64  Mpidr
  )
{
  UINT64  Regs[18];
  UINTN   Index;

  for (Index = 0; Index < ARRAY_SIZE (Regs); Index++) {
    Regs[Index] = 0;
  }

  Regs[0] = PSCI_AFFINITY_INFO_64;
  Regs[1] = Mpidr;
  ItsShimSmcForward (Regs);
  return Regs[0];
}

/**
  跟踪使核经入口进入 OS 的 PSCI 调用：TF-A 在 EL2（最高的 Non-secure 异常级别，
  PSCI DEN0022F.b 6.4.1）进入该入口，而垫片须在 EL2 重新设置之后才能在 EL1 继续执行。
  因此，交给 TF-A 的是垫片的入口，OS 的入口另行记录。厂商自定义 hypervisor 调用由
  垫片处理；会注册自身入口的服务被拒绝。其他调用原样转发给 EL3。
**/
STATIC
VOID
HandleSmc (
  IN OUT ITS_SHIM_FRAME  *Frame
  )
{
  ITS_SHIM_STATE  *State;
  ITS_SHIM_CPU    *Cpu;
  UINT32          Function;
  UINTN           Index;
  UINT64          Mask;
  UINT64          Saved;
  UINT64          Affinity;
  UINTN           EntryReg;
  BOOLEAN         CpuOn;
  BOOLEAN         BigEndian;

  State     = ITS_SHIM_STATE_PTR;
  Function  = (UINT32)Frame->X[0];
  Mask      = ((Function & BIT30) != 0) ? MAX_UINT64 : MAX_UINT32;   // SMC64 或 SMC32 调用约定
  BigEndian = (READ_SYSREG (sctlr_el1) & SCTLR_EE) != 0;

  ItsShimAtomicAdd (&State->Smc, 1);

  //
  // 被截获的 SMC 的首选返回地址是该 SMC 指令本身（Arm ARM D1.4）。
  //
  SkipInstruction (Frame, 4);

  //
  // owning entity 6 的快速调用（SMCCC DEN0028F 6.2）：OS 可以使用 HVC 或 SMC 中的任一种
  // （FADT 指示 OS 使用 SMC）。
  //
  if (((Function & BIT31) != 0) && (((Function >> 24) & 0x3F) == SMCCC_OWNER_VENDOR_HYP)) {
    HandleHvc (Frame);
    return;
  }

  //
  // RK3588 的 TF-A 未编入这些服务（SDEI_SUPPORT = 0，没有 SPMD），因此这一处理目前不改变
  // 任何行为；当 TF-A 编入这些服务时，这一处理使它们仍不可用。
  //
  if (((Function >= SDEI_FID_FIRST) && (Function <= SDEI_FID_LAST)) || (Function == FFA_SECONDARY_EP_REGISTER_64)) {
    Frame->X[0] = SMCCC_NOT_SUPPORTED;
    return;
  }

  switch (Function) {
    case PSCI_CPU_ON_32:
    case PSCI_CPU_ON_64:
      CpuOn    = TRUE;
      Index    = ItsShimCpuIndex (Frame->X[1] & Mask);
      EntryReg = 2;
      break;

    case PSCI_CPU_SUSPEND_32:
    case PSCI_CPU_SUSPEND_64:
      CpuOn    = FALSE;
      Index    = ItsShimCpuIndex (READ_SYSREG (mpidr_el1));
      EntryReg = 2;
      break;

    case PSCI_CPU_DEFAULT_SUSPEND_32:
    case PSCI_CPU_DEFAULT_SUSPEND_64:
    case PSCI_SYSTEM_SUSPEND_32:
    case PSCI_SYSTEM_SUSPEND_64:
      CpuOn    = FALSE;
      Index    = ItsShimCpuIndex (READ_SYSREG (mpidr_el1));
      EntryReg = 1;
      break;

    default:
      ItsShimSmcForward (Frame->X);
      return;
  }

  if (Index >= ITS_SHIM_MAX_CPUS) {
    //
    // 垫片未知的核会绕开垫片在 EL2 进入 OS：拒绝该调用，不转发。
    //
    Frame->X[0] = PSCI_E_INVALID_PARAMS;
    return;
  }

  Cpu = &State->Cpu[Index];
  if (CpuOn) {
    if (!EntryValid (Frame->X[2] & Mask)) {
      Frame->X[0] = PSCI_E_INVALID_ADDRESS;
      ItsShimLog (ITS_SHIM_LOG_CPU_ON, Index, Frame->X[2] & Mask, Frame->X[0]);
      return;
    }

    //
    // CPU_ON 槽位同一时刻仅属于一个调用：当第一个调用仍在进行时，对同一个核的第二个
    // CPU_ON 得到 ON_PENDING，与 PSCI 对正在开启的核的返回值相同。
    //
    if (ItsShimAtomicExchange32 (&Cpu->OnPending, 1) != 0) {
      Frame->X[0] = PSCI_E_ON_PENDING;
      return;
    }

    //
    // 仅处于关闭状态的核才交给 TF-A。TF-A v2.13.0–v2.15.0 快照（v2.16.0 与
    // lts-v2.14.15 已修复）先把 CPU_ON 的入口写入目标核的热启动入口
    // （psci_cpu_on()，lib/psci/psci_main.c），然后才发现该核已开启
    // （psci_cpu_on_start()，psci_on.c）；而从断电的 CPU_SUSPEND 唤醒的核也经同一个
    // 入口进入（psci_warmboot_entrypoint()，psci_common.c）。因此，对在线核的 CPU_ON
    // 虽然得到 PSCI 的 ALREADY_ON（DEN0022F.b 5.6.2，第 57 页），却会在该核处于空闲
    // 状态时改变它的恢复位置：该核会从垫片的 CPU_ON 入口恢复，而此时没有进行中的
    // CPU_ON。本调用占用槽位期间，该核不可能在垫片不知情时从关闭变为开启：仅 CPU_ON
    // 能开启核，而来自 EL1 的每个 CPU_ON 都经过此处。
    //
    Affinity = CoreState (Frame->X[1] & Mask);
    if (Affinity != PSCI_AFFINITY_OFF) {
      ItsShimAtomicExchange32 (&Cpu->OnPending, 0);
      if (Affinity == PSCI_AFFINITY_ON) {
        Frame->X[0] = PSCI_E_ALREADY_ON;
      } else if (Affinity == PSCI_AFFINITY_ON_PENDING) {
        Frame->X[0] = PSCI_E_ON_PENDING;
      } else if (Affinity == PSCI_E_INVALID_PARAMS) {
        Frame->X[0] = PSCI_E_INVALID_PARAMS;
      } else {
        Frame->X[0] = PSCI_E_INTERNAL_FAILURE;   // AFFINITY_INFO 的其他返回值在 CPU_ON 中没有对应的返回码
      }

      ItsShimLog (ITS_SHIM_LOG_CPU_ON, Index, Frame->X[2] & Mask, Frame->X[0]);
      return;
    }

    //
    // 核以调用者的字节序进入（DEN0022F.b 6.4.3）。无论 TF-A 使用何种屏障，该屏障都
    // 使槽位在 PSCI 启动该核之前对它可见。
    //
    Cpu->OnEntry     = Frame->X[2] & Mask;
    Cpu->OnContext   = Frame->X[3] & Mask;
    Cpu->OnBigEndian = BigEndian;
    Saved            = Frame->X[2];
    Frame->X[2]      = (UINT64)(UINTN)ItsShimCpuOnEntry;
    __asm__ volatile ("dsb ish" : : : "memory");
    ItsShimSmcForward (Frame->X);
    Frame->X[2] = Saved;
    if (Frame->X[0] != PSCI_E_SUCCESS) {
      //
      // 核未启动（ALREADY_ON、INVALID_PARAMETERS 等），因此它不会释放槽位。
      //
      ItsShimAtomicExchange32 (&Cpu->OnPending, 0);
    }

    ItsShimLog (ITS_SHIM_LOG_CPU_ON, Index, Saved & Mask, Frame->X[0]);   // 槽位此时可能已属于之后的调用
    return;
  }

  //
  // 挂起：槽位仅属于调用核。待机状态不使用入口即返回此处，此时入口可以是任何值
  // （Linux 传入 0），因此不检查入口。当断电状态没有入口时，核唤醒后以
  // ITS_SHIM_PANIC_NO_ENTRY 结束（ItsShimSecondaryMain()）。
  //
  Cpu->ResumeEntry     = Frame->X[EntryReg] & Mask;
  Cpu->ResumeContext   = Frame->X[EntryReg + 1] & Mask;
  Cpu->ResumeBigEndian = BigEndian;
  Saved                = Frame->X[EntryReg];
  Frame->X[EntryReg]   = (UINT64)(UINTN)ItsShimResumeEntry;
  __asm__ volatile ("dsb ish" : : : "memory");
  ItsShimSmcForward (Frame->X);
  Frame->X[EntryReg] = Saved;
}

/**
  厂商自定义 hypervisor 服务调用，经 HVC 或 SMC 发出：SMCCC 查询，供 OS 或工具确认
  垫片存在；状态查询；保护固件调用（RK3588Dxe 在 ExitBootServices 时调用）；以及
  主动触发 panic 的测试调用（仅诊断模式）。HVC 的首选返回地址是下一条指令。
**/
STATIC
VOID
HandleHvc (
  IN OUT ITS_SHIM_FRAME  *Frame
  )
{
  ITS_SHIM_STATE  *State;

  State = ITS_SHIM_STATE_PTR;
  ItsShimAtomicAdd (&State->Hvc, 1);

  switch ((UINT32)Frame->X[0]) {
    case ITS_SHIM_HVC_CALL_COUNT:
      Frame->X[0] = ITS_SHIM_HVC_CALLS;
      break;

    case ITS_SHIM_HVC_CALL_UID:
      Frame->X[0] = ITS_SHIM_UID0;
      Frame->X[1] = ITS_SHIM_UID1;
      Frame->X[2] = ITS_SHIM_UID2;
      Frame->X[3] = ITS_SHIM_UID3;
      break;

    case ITS_SHIM_HVC_REVISION:
      Frame->X[0] = ITS_SHIM_VERSION;
      Frame->X[1] = 0;
      break;

    case ITS_SHIM_HVC_STATE:
      Frame->X[0] = ITS_SHIM_SIGNATURE;
      Frame->X[1] = ITS_SHIM_BASE;
      Frame->X[2] = ITS_SHIM_VERSION;
      Frame->X[3] = ITS_SHIM_SIZE;
      break;

    case ITS_SHIM_HVC_PROTECT_FIRMWARE:
      ItsShimProtectFirmware ();
      Frame->X[0] = 0;
      break;

    case ITS_SHIM_HVC_TEST_PANIC:
      if ((State->Mode & ITS_SHIM_MODE_PROBE) != 0) {
        ItsShimPanic (Frame, ITS_SHIM_PANIC_TEST);
      }

      Frame->X[0] = SMCCC_NOT_SUPPORTED;
      break;

    default:
      Frame->X[0] = SMCCC_NOT_SUPPORTED;
      break;
  }
}

VOID
ItsShimHandleLower (
  IN OUT ITS_SHIM_FRAME  *Frame
  )
{
  ITS_SHIM_STATE  *State;
  UINT64          Start;
  UINT64          Ticks;

  State = ITS_SHIM_STATE_PTR;
  ItsShimAtomicAdd (&State->Traps, 1);

  switch ((Frame->Esr >> ESR_EC_SHIFT) & 0x3F) {
    case ESR_EC_SMC64:
      //
      // 该陷入频繁发生（空闲循环中的 CPU_SUSPEND），且可能长时间不返回：不计时，也不
      // 发布统计。
      //
      HandleSmc (Frame);
      return;

    case ESR_EC_DABT_LOW:
      Start = Counter ();
      HandleDataAbort (Frame);
      break;

    case ESR_EC_HVC64:
    case ESR_EC_HVC32:
      Start = Counter ();
      HandleHvc (Frame);
      break;

    default:
      Start = Counter ();
      InjectException (Frame);
      break;
  }

  Ticks = Counter () - Start;
  if (Ticks > State->MaxTrapTicks) {
    ItsShimAtomicMax (&State->MaxTrapTicks, Ticks);
    // 近似诊断值：多核同时刷新上限时，MaxTrapEsr 可能与 MaxTrapTicks 不对应同一次陷入。
    State->MaxTrapEsr = Frame->Esr;
  }

  PublishStats ();
}

VOID
ItsShimPanic (
  IN ITS_SHIM_FRAME  *Frame,
  IN UINTN           Reason
  )
{
  ITS_SHIM_STATE  *State;
  UINT64          Line;
  UINT64          Addr;
  UINT64          Regs[18];
  UINTN           Index;

  State = ITS_SHIM_STATE_PTR;

  //
  // 仅记录第一次 panic；之后 panic 的核仅等待复位。
  //
  if (AtomicCompareExchange64 (&State->Panic, 0, Reason) == 0) {
    State->PanicEsr = (Frame != NULL) ? Frame->Esr : 0;
    State->PanicElr = (Frame != NULL) ? Frame->Elr : 0;
    State->PanicFar = (Frame != NULL) ? Frame->Far : 0;
    State->PanicCpu = READ_SYSREG (mpidr_el1);

    //
    // 把全部内容留在 DRAM 中：这些内容在热复位后保留，下一次启动把它保存为上一次启动的
    // 记录，不运行垫片（ItsShimInstall()），并报告这次 panic。
    //
    Line = DcacheLine ();
    for (Addr = ITS_SHIM_BASE; Addr < ITS_SHIM_BASE + sizeof (ITS_SHIM_STATE); Addr += Line) {
      __asm__ volatile ("dc civac, %0" : : "r" (Addr) : "memory");
    }

    __asm__ volatile ("dsb sy" : : : "memory");

    for (Index = 0; Index < ARRAY_SIZE (Regs); Index++) {
      Regs[Index] = 0;
    }

    Regs[0] = PSCI_SYSTEM_RESET;
    ItsShimSmcForward (Regs);
  }

  for ( ; ;) {
    __asm__ volatile ("wfe");
  }
}
