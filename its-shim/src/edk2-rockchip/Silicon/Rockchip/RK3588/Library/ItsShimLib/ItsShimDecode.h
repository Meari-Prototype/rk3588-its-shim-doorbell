/** @file
 *
 *  RK3588 GIC-600 ITS 的 EL2 垫片：译码硬件未在 ESR_EL2 中描述（ISV = 0）的
 *  load/store 指令。
 *
 *  本文件不依赖垫片状态，因此可以在宿主机上编译与测试。
 *
 *  Copyright (c) 2026, Meari
 *
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 **/

#ifndef ITS_SHIM_DECODE_H_
#define ITS_SHIM_DECODE_H_

//
// 访问的寻址方式，Arm ARM C6.2（load/store 指令类别）。
//
#define ITS_SHIM_ADDR_OFFSET  0     // [Rn, #imm] 或 [Rn, Rm{, extend}]，无写回
#define ITS_SHIM_ADDR_PRE     1     // [Rn, #imm]!
#define ITS_SHIM_ADDR_POST    2     // [Rn], #imm

//
// 加载值的扩展方式。
//
#define ITS_SHIM_EXT_NONE     0     // 零扩展到 64 位
#define ITS_SHIM_EXT_SIGN64   1     // LDRSB/LDRSH/LDRSW Xt、LDPSW
#define ITS_SHIM_EXT_SIGN32   2     // LDRSB/LDRSH Wt：符号扩展到 32 位，高半部分为零

typedef struct {
  UINT8     Pair;         // LDP/STP/LDPSW/LDNP/STNP：两个寄存器，地址连续
  UINT8     Load;
  UINT8     Size;         // 每个寄存器的字节数：1、2、4 或 8
  UINT8     Extend;       // ITS_SHIM_EXT_*
  UINT8     Rt;
  UINT8     Rt2;          // 仅用于成对访问
  UINT8     Rn;           // 基址寄存器，31 = SP
  UINT8     Addressing;   // ITS_SHIM_ADDR_*
  UINT8     RegOffset;    // 偏移为 Rm，经扩展与移位
  UINT8     Rm;           // 31 = XZR
  UINT8     Option;       // Rm 的扩展方式：2 UXTW，3 LSL（UXTX），6 SXTW，7 SXTX
  UINT8     Shift;        // 扩展后 Rm 的左移位数
  INT64     Imm;          // 字节偏移（立即数形式）
} ITS_SHIM_ACCESS;

/**
  译码 A64 通用寄存器的 load 或 store 指令。

  支持：LDR/STR（立即数无符号偏移；立即数前变址/后变址；非缩放的
  LDUR/STUR；寄存器偏移）及其字节、半字与带符号变体，LDP/STP/LDPSW
  （偏移、前变址/后变址）与 LDNP/STNP。
  不支持（返回 FALSE）：SIMD&FP 寄存器、PRFM、独占访问、
  load-acquire/store-release、原子指令、LDTR/STTR（非特权）、LDRAA/LDRAB、
  字面量加载，以及 Arm ARM 标为 UNALLOCATED 或 UNPREDICTABLE、且与此处相关的
  各种编码（Rn == Rt 且 Rn != 31 时的写回，Rt == Rt2 的 LDP）。

  @param[in]   Insn    指令。
  @param[out]  Access  指令的描述。

  @retval TRUE   译码成功。
  @retval FALSE  不是垫片模拟的指令。
**/
BOOLEAN
ItsShimDecode (
  IN  UINT32           Insn,
  OUT ITS_SHIM_ACCESS  *Access
  );

#endif // ITS_SHIM_DECODE_H_
