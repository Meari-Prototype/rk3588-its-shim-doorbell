//
//  RK3588 GIC-600 ITS 的 EL2 垫片：异常向量与入口。
//
//  Copyright (c) 2026, Meari
//
//  SPDX-License-Identifier: BSD-2-Clause-Patent
//

#include <AsmMacroLib.h>
#include "ItsShimInternal.h"

//
// 把 X2-X30 与异常寄存器存入 SP 处的帧。调用前 X0 与 X1 须已存入 [SP]。
// X2 与 X3 保存之后被改写。
//
  .macro SAVE_FRAME
  stp   x2, x3, [sp, #0x10]
  stp   x4, x5, [sp, #0x20]
  stp   x6, x7, [sp, #0x30]
  stp   x8, x9, [sp, #0x40]
  stp   x10, x11, [sp, #0x50]
  stp   x12, x13, [sp, #0x60]
  stp   x14, x15, [sp, #0x70]
  stp   x16, x17, [sp, #0x80]
  stp   x18, x19, [sp, #0x90]
  stp   x20, x21, [sp, #0xa0]
  stp   x22, x23, [sp, #0xb0]
  stp   x24, x25, [sp, #0xc0]
  stp   x26, x27, [sp, #0xd0]
  stp   x28, x29, [sp, #0xe0]
  mrs   x2, elr_el2
  stp   x30, x2, [sp, #ITS_SHIM_FRAME_X30]
  mrs   x2, spsr_el2
  mrs   x3, esr_el2
  stp   x2, x3, [sp, #ITS_SHIM_FRAME_SPSR]
  mrs   x2, far_el2
  mrs   x3, hpfar_el2
  stp   x2, x3, [sp, #ITS_SHIM_FRAME_FAR]
  .endm

//
// 垫片不预期的任何异常。出错的可能正是当前使用的栈（栈溢出到保护页时，在同一个栈上
// 会再次出错）。因此，切换到本核的异常栈，其栈顶由 ItsShimInitCpu() 写入 TPIDR_EL2。
// SP_EL0 用作暂存，以腾出 X0：异常处理始终使用 SP_EL2，因此可以写 SP_EL0。
// OS 的 SP_EL0 值随之丢失，但 ItsShimPanic() 无论如何都会复位系统。
//
  .macro PANIC_ENTRY Reason
  msr   sp_el0, x0
  mrs   x0, tpidr_el2
  mov   sp, x0
  mrs   x0, sp_el0
  sub   sp, sp, #ITS_SHIM_FRAME_SIZE
  stp   x0, x1, [sp]
  mov   x1, #\Reason
  b     PanicCommon
  .endm

//
// 异常向量（Arm ARM D1.10.2）。仅预期来自 EL1/EL0 的同步异常：HCR_EL2.IMO/FMO/AMO
// 为 0，中断与 SError 交给 EL1 处理；垫片自身绝不能出错。
//
  .section .text.ItsShimVectors, "ax"
  .align 11
  .org  0x0
  .global ASM_PFX(ItsShimVectors)
ASM_PFX(ItsShimVectors):
  // 当前 EL，使用 SP_EL0
  PANIC_ENTRY ITS_SHIM_PANIC_EL2_SYNC
  .org  0x080
  PANIC_ENTRY ITS_SHIM_PANIC_EL2_IRQ
  .org  0x100
  PANIC_ENTRY ITS_SHIM_PANIC_EL2_FIQ
  .org  0x180
  PANIC_ENTRY ITS_SHIM_PANIC_EL2_SERROR

  // 当前 EL，使用 SP_ELx
  .org  0x200
  PANIC_ENTRY ITS_SHIM_PANIC_EL2_SYNC
  .org  0x280
  PANIC_ENTRY ITS_SHIM_PANIC_EL2_IRQ
  .org  0x300
  PANIC_ENTRY ITS_SHIM_PANIC_EL2_FIQ
  .org  0x380
  PANIC_ENTRY ITS_SHIM_PANIC_EL2_SERROR

  // 低异常级别，AArch64
  .org  0x400
  b     LowerSync
  .org  0x480
  PANIC_ENTRY ITS_SHIM_PANIC_LOW_IRQ
  .org  0x500
  PANIC_ENTRY ITS_SHIM_PANIC_LOW_FIQ
  .org  0x580
  PANIC_ENTRY ITS_SHIM_PANIC_LOW_SERROR

  // 低异常级别，AArch32
  .org  0x600
  b     LowerSync
  .org  0x680
  PANIC_ENTRY ITS_SHIM_PANIC_LOW32_ASYNC
  .org  0x700
  PANIC_ENTRY ITS_SHIM_PANIC_LOW32_ASYNC
  .org  0x780
  PANIC_ENTRY ITS_SHIM_PANIC_LOW32_ASYNC
  .org  0x800

LowerSync:
  sub   sp, sp, #ITS_SHIM_FRAME_SIZE
  stp   x0, x1, [sp]
  SAVE_FRAME
  mov   x0, sp
  bl    ASM_PFX(ItsShimHandleLower)
  ldp   x30, x0, [sp, #ITS_SHIM_FRAME_X30]
  msr   elr_el2, x0
  ldr   x0, [sp, #ITS_SHIM_FRAME_SPSR]
  msr   spsr_el2, x0
  ldp   x0, x1, [sp, #0x00]
  ldp   x2, x3, [sp, #0x10]
  ldp   x4, x5, [sp, #0x20]
  ldp   x6, x7, [sp, #0x30]
  ldp   x8, x9, [sp, #0x40]
  ldp   x10, x11, [sp, #0x50]
  ldp   x12, x13, [sp, #0x60]
  ldp   x14, x15, [sp, #0x70]
  ldp   x16, x17, [sp, #0x80]
  ldp   x18, x19, [sp, #0x90]
  ldp   x20, x21, [sp, #0xa0]
  ldp   x22, x23, [sp, #0xb0]
  ldp   x24, x25, [sp, #0xc0]
  ldp   x26, x27, [sp, #0xd0]
  ldp   x28, x29, [sp, #0xe0]
  add   sp, sp, #ITS_SHIM_FRAME_SIZE
  eret

PanicCommon:
  // X1 为原因；被中断时的 X0/X1 位于 [SP]。
  SAVE_FRAME
  mov   x0, sp
  bl    ASM_PFX(ItsShimPanic)
1:
  wfe
  b     1b

//
// 用 ItsShimInstall 建立的页表开启 EL2 stage 1 MMU。
// 无需栈。改写 X9。
//
EnableEl2Mmu:
  MOV64 (x9, ITS_SHIM_MAIR_EL2)
  msr   mair_el2, x9
  MOV64 (x9, ITS_SHIM_TCR_EL2)
  msr   tcr_el2, x9
  MOV64 (x9, ITS_SHIM_EL2_TTBR)
  msr   ttbr0_el2, x9
  isb
  tlbi  alle2
  ic    iallu
  dsb   nsh
  isb
  MOV64 (x9, ITS_SHIM_SCTLR_EL2)
  msr   sctlr_el2, x9
  isb
  ret

//
// VOID ItsShimLaunchPrimary (UINTN StackTop, UINTN El1Vbar, UINTN Sctlr)
//
// EL1 在当前使用的栈上、从返回地址继续执行；EL2 的 SP_EL2 设为 StackTop。
//
ASM_FUNC (ItsShimLaunchPrimary)
  mov   x12, x30
  mov   x13, sp
  msr   sp_el1, x13
  msr   vbar_el1, x1
  and   x2, x2, #(1 << 12)          // 把 SCTLR_EL2.I 保留为 SCTLR_EL1.I
  MOV64 (x9, ITS_SHIM_SCTLR_EL1)
  orr   x2, x2, x9
  msr   sctlr_el1, x2
  mov   x9, #(3 << 20)              // CPACR_EL1.FPEN：FP/SIMD 访问不产生陷入
  msr   cpacr_el1, x9
  bl    EnableEl2Mmu
  msr   spsel, #1
  mov   sp, x0
  msr   elr_el2, x12
  mov   x9, #ITS_SHIM_SPSR_EL1H
  msr   spsr_el2, x9
  isb
  //
  // HCR_EL2（ItsShimInitCpu()）与 EL1 各寄存器已取得最终值：作废此前产生的任何
  // EL1&0 TLB 条目（其间可能有推测执行的 AT，Cortex-A55 勘误 1530923），然后进入 EL1。
  //
  tlbi  alle1
  dsb   nsh
  isb
  eret

//
// 代替 OS 入口交给 PSCI 的入口：CPU_ON，以及 CPU_SUSPEND、CPU_DEFAULT_SUSPEND 与
// SYSTEM_SUSPEND。PSCI 以已实现的最高 Non-secure 异常级别（此处为 EL2）进入核，
// 此时 MMU 关闭（DEN0022F.b 6.4.1、6.4.3）。
//
ASM_FUNC (ItsShimCpuOnEntry)
  mov   x20, #ITS_SHIM_ENTRY_CPU_ON
  b     SecondaryCommon

ASM_FUNC (ItsShimResumeEntry)
  mov   x20, #ITS_SHIM_ENTRY_RESUME

SecondaryCommon:
  mrs   x9, CurrentEL
  cmp   x9, #(2 << 2)
  b.ne  2f                          // 不在 EL2：垫片无法处理
  msr   spsel, #1
  mrs   x9, mpidr_el1
  ubfx  x19, x9, #8, #8             // Aff1，即核的序号（ItsShimCpuIndex）
  cmp   x19, #ITS_SHIM_MAX_CPUS
  b.hs  2f
  //
  // 在任何可能出错的操作之前设置向量与异常栈，使出错时进入 ItsShimPanic() 并留下记录。
  // EL2 映射为恒等映射：MMU 关闭时这两个地址同样有效。
  //
  adrp  x9, ASM_PFX(ItsShimVectors)
  add   x9, x9, :lo12:ASM_PFX(ItsShimVectors)
  msr   vbar_el2, x9
  MOV64 (x10, ITS_SHIM_ESTACK_BASE)
  add   x11, x19, #1
  lsl   x11, x11, #ITS_SHIM_ESTACK_SHIFT
  add   x10, x10, x11
  msr   tpidr_el2, x10
  isb
  bl    EnableEl2Mmu
  MOV64 (x10, ITS_SHIM_STACK_BASE)
  add   x11, x19, #1
  lsl   x11, x11, #ITS_SHIM_STACK_SHIFT
  add   sp, x10, x11
  mov   x0, x19
  mov   x1, x20
  bl    ASM_PFX(ItsShimSecondaryMain)  // 同时设置 SCTLR_EL1
  ldp   x9, x10, [x0]               // ITS_SHIM_CPU.LaunchEntry、.LaunchContext
  msr   elr_el2, x9
  mov   x0, x10
  mov   x9, #ITS_SHIM_SPSR_EL1H
  msr   spsr_el2, x9
  isb
  tlbi  alle1                       // 与 ItsShimLaunchPrimary 中相同
  dsb   nsh
  isb
  eret
2:
  wfe
  b     2b

//
// VOID ItsShimSmcForward (UINT64 *Regs)
//
ASM_FUNC (ItsShimSmcForward)
  stp   x19, x30, [sp, #-16]!
  mov   x19, x0
  ldp   x0, x1, [x19, #0x00]
  ldp   x2, x3, [x19, #0x10]
  ldp   x4, x5, [x19, #0x20]
  ldp   x6, x7, [x19, #0x30]
  ldp   x8, x9, [x19, #0x40]
  ldp   x10, x11, [x19, #0x50]
  ldp   x12, x13, [x19, #0x60]
  ldp   x14, x15, [x19, #0x70]
  ldp   x16, x17, [x19, #0x80]
  smc   #0
  stp   x0, x1, [x19, #0x00]
  stp   x2, x3, [x19, #0x10]
  stp   x4, x5, [x19, #0x20]
  stp   x6, x7, [x19, #0x30]
  stp   x8, x9, [x19, #0x40]
  stp   x10, x11, [x19, #0x50]
  stp   x12, x13, [x19, #0x60]
  stp   x14, x15, [x19, #0x70]
  stp   x16, x17, [x19, #0x80]
  ldp   x19, x30, [sp], #16
  ret
