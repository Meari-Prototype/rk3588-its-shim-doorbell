/** @file
 *
 *  RK3588 GIC-600 ITS 的 EL2 垫片：译码硬件未在 ESR_EL2 中描述（ISV = 0）的
 *  load/store 指令。
 *
 *  编码依据：Arm ARM（DDI 0487）C4.1.66 "Loads and Stores"，以及下文引用的
 *  C6.2 各指令页。
 *
 *  Copyright (c) 2026, Meari
 *
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 **/

#include <Base.h>

#include "ItsShimDecode.h"

STATIC
INT64
DecodeSignExtend (
  IN UINT64  Value,
  IN UINTN   Bits
  )
{
  UINT64  Sign;

  Sign  = 1ULL << (Bits - 1);
  Value = Value & ((1ULL << Bits) - 1);
  return (INT64)((Value ^ Sign) - Sign);
}

BOOLEAN
ItsShimDecode (
  IN  UINT32           Insn,
  OUT ITS_SHIM_ACCESS  *Access
  )
{
  UINT32  Opc;
  UINT32  Size;
  UINT32  Mode;

  Access->Pair       = 0;
  Access->Load       = 0;
  Access->Size       = 0;
  Access->Extend     = ITS_SHIM_EXT_NONE;
  Access->Rt         = (UINT8)(Insn & 31);
  Access->Rt2        = 0;
  Access->Rn         = (UINT8)((Insn >> 5) & 31);
  Access->Addressing = ITS_SHIM_ADDR_OFFSET;
  Access->RegOffset  = 0;
  Access->Rm         = 0;
  Access->Option     = 0;
  Access->Shift      = 0;
  Access->Imm        = 0;

  if ((Insn & BIT26) != 0) {
    // SIMD&FP 寄存器（V = 1）：OS 访问 GIC 寄存器时从不使用。
    return FALSE;
  }

  if ((Insn & 0x3A000000) == 0x28000000) {
    //
    // Load/store pair，位 [29:27] = 101，位 25 = 0：LDNP/STNP（C6.2.176、
    // C6.2.322），LDP/STP（C6.2.177、C6.2.323），LDPSW（C6.2.178）。
    // opc [31:30]，mode [24:23]，L [22]，imm7 [21:15]，Rt2 [14:10]。
    //
    Opc            = Insn >> 30;
    Mode           = (Insn >> 23) & 3;     // 0 不分配（no-allocate），1 后变址，2 偏移，3 前变址
    Access->Load   = (UINT8)((Insn >> 22) & 1);
    Access->Rt2    = (UINT8)((Insn >> 10) & 31);
    Access->Pair   = 1;

    if (Opc == 3) {
      return FALSE;                        // 未分配的编码
    }

    if ((Opc == 1) && ((Access->Load == 0) || (Mode == 0))) {
      return FALSE;                        // STGP（MTE），或未分配的编码
    }

    Access->Size   = (Opc == 2) ? 8 : 4;
    Access->Extend = (Opc == 1) ? ITS_SHIM_EXT_SIGN64 : ITS_SHIM_EXT_NONE;
    Access->Imm    = DecodeSignExtend ((Insn >> 15) & 0x7F, 7) * Access->Size;
    if (Mode == 1) {
      Access->Addressing = ITS_SHIM_ADDR_POST;
    } else if (Mode == 3) {
      Access->Addressing = ITS_SHIM_ADDR_PRE;
    }

    if (Access->Load && (Access->Rt == Access->Rt2)) {
      return FALSE;                        // CONSTRAINED UNPREDICTABLE
    }

    if ((Access->Addressing != ITS_SHIM_ADDR_OFFSET) && (Access->Rn != 31) &&
        ((Access->Rn == Access->Rt) || (Access->Rn == Access->Rt2)))
    {
      return FALSE;                        // 写回到传输寄存器：UNPREDICTABLE
    }

    return TRUE;
  }

  //
  // Load/store register，位 [29:27] = 111：size [31:30]，opc [23:22]。
  // opc：0 存储，1 加载，2 带符号加载到 64 位，3 带符号加载到 32 位。
  //
  Size = Insn >> 30;
  Opc  = (Insn >> 22) & 3;
  if ((Insn & 0x3B000000) == 0x39000000) {
    //
    // 无符号立即数偏移（C6.2.193 LDR (immediate) 及同类指令）：
    // imm12 [21:10]，按访问大小缩放。
    //
    Access->Imm = (INT64)(((Insn >> 10) & 0xFFF) << Size);
  } else if ((Insn & 0x3B200000) == 0x38000000) {
    //
    // imm9 [20:12]；位 [11:10]：0 非缩放（LDUR/STUR），1 后变址，
    // 2 非特权（LDTR/STTR，不支持），3 前变址。
    //
    Mode        = (Insn >> 10) & 3;
    Access->Imm = DecodeSignExtend ((Insn >> 12) & 0x1FF, 9);
    if (Mode == 2) {
      return FALSE;
    }

    if (Mode == 1) {
      Access->Addressing = ITS_SHIM_ADDR_POST;
    } else if (Mode == 3) {
      Access->Addressing = ITS_SHIM_ADDR_PRE;
    }
  } else if ((Insn & 0x3B200C00) == 0x38200800) {
    //
    // 寄存器偏移（C6.2.195 LDR (register)）：Rm [20:16]，option [15:13]，
    // S [12]。option<1> 必须为 1。
    //
    Access->Option = (UINT8)((Insn >> 13) & 7);
    if ((Access->Option & 2) == 0) {
      return FALSE;
    }

    Access->RegOffset = 1;
    Access->Rm        = (UINT8)((Insn >> 16) & 31);
    Access->Shift     = (UINT8)((((Insn >> 12) & 1) != 0) ? Size : 0);
  } else {
    return FALSE;
  }

  if (((Size == 3) && (Opc >= 2)) || ((Size == 2) && (Opc == 3))) {
    return FALSE;                          // PRFM/PRFUM，或未分配的编码
  }

  Access->Load   = (UINT8)(Opc != 0);
  Access->Size   = (UINT8)(1U << Size);
  Access->Extend = (Opc == 2) ? ITS_SHIM_EXT_SIGN64 :
                   ((Opc == 3) ? ITS_SHIM_EXT_SIGN32 : ITS_SHIM_EXT_NONE);

  if ((Access->Addressing != ITS_SHIM_ADDR_OFFSET) && (Access->Rn != 31) && (Access->Rn == Access->Rt)) {
    return FALSE;                          // 写回到传输寄存器：UNPREDICTABLE
  }

  return TRUE;
}
