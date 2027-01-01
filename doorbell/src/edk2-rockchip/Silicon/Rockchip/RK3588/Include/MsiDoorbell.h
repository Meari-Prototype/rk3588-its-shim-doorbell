/** @file
 *
 *  由 PMU Cortex-M0 转发的 MSI 门铃，经 TF-A 的 SiP 服务启动。
 *
 *  每个 MSI 向量在预留的 DRAM 中有一个门铃字，作为仅含一个 SPI 的 GIC MSI
 *  Frame 描述给 OS（置 SPI Count/Base Select，OS 不读 Frame 的寄存器）：MSI
 *  地址为 Frame 基址 + 0x40，数据为 INTID。MCU 轮询门铃字，把非 0 的门铃字
 *  写回 0，再经 GICD_SETSPI_NSR 产生对应的 SPI。
 *
 *  标为 "ABI" 的取值须与 TF-A 补丁
 *  arm-trusted-firmware-patches/0010-feat-rk3588-add-MSI-doorbells-forwarded-by-the-PMU-C.patch
 *  中的 msi_doorbell_abi.h 与 rockchip_sip_svc.h 一致。
 *
 *  Copyright (c) 2026, Meari
 *
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 **/

#ifndef MSI_DOORBELL_H_
#define MSI_DOORBELL_H_

//
// SiP 调用（ABI）。
//
// VERSION 返回服务版本（bit31:16 为主版本，bit15:0 为次版本）；不含本服务的
// BL31 返回 SMC_UNK（-1）。
//
// START 的参数为门铃块地址（MSI_DOORBELL_BLOCK_BASE，TF-A 仅接受这一个）、
// 槽 0 的 INTID、槽数与轮询的槽掩码；为使掩码能有 64 位，它是 SMC64 调用。
// 第一次成功的 START 锁存 INTID 与掩码，此后的调用必须给出相同的值。返回 0
// 或 MSI_DOORBELL_SIP_E_* 之一。
//
// STOP 停止 MCU 并保持其复位，返回 0。MSI_DOORBELL_SIP_E_TIMEOUT 表示 TF-A
// 没有确认 MCU 已停在 WFI 中、总线空闲，因而没有复位 MCU：MCU 可能仍在访问
// 门铃块，门铃块不得释放。
//
// SEAL 使 TF-A 拒绝此后的每一次 START，直到下一次冷启动或系统复位；STOP 仍
// 然允许。固件在作出门铃决定之后、任何第三方代码（option ROM、驱动、OS 加载
// 器）运行之前发出 SEAL，此后启动的任何代码都不能让 MCU 写固件没有预留的内
// 存。返回 0。
//
// STATUS 报告服务的状态：x0 为 0；x1 的 bit15:0 为
// MSI_DOORBELL_TFA_* 标志，bit31:16 为本次启动中读回 SRAM 区 7 时不符的字数
// （TF-A 调试版；取最近一次发现不符的读回，从未不符时取最近一次读回）；x2 的
// bit15:0 为停止超时次数，bit31:16 为总线空闲超时次数（自 BL31 初始化起计，
// 到 0xFFFF 封顶）；x3 为同一次读回中第一个不符的字的地址；x4 为 BL31
// 初始化时读回上一次启动留下的区 7、第一个不符的字的地址，没有时为 0；x5 与
// x6 为同一次读回中不符的字数与测试字 0xFF0FF040 的值，没有读回时
// 为 0。测试字位于调试版 BL31 清零的空闲区，未被改写时为 0；启动阶段在更低的
// 地址写区 7 时，x4 不是测试字，测试字的改动仍由 x6 与
// MSI_DOORBELL_TFA_SRAM_PREV_TEST 报告。SEAL 之后仍允许。
//
#define MSI_DOORBELL_SIP_START    0xC2000030
#define MSI_DOORBELL_SIP_STOP     0x82000031
#define MSI_DOORBELL_SIP_VERSION  0x82000032
#define MSI_DOORBELL_SIP_SEAL     0x82000033
#define MSI_DOORBELL_SIP_STATUS   0x82000034

#define MSI_DOORBELL_SVC_VERSION_MAJOR         1
#define MSI_DOORBELL_SVC_VERSION_MIN_MINOR     1    // 支持 SEAL 所需的最低次版本
#define MSI_DOORBELL_SVC_VERSION_STATUS_MINOR  2    // 支持 STATUS 所需的最低次版本
#define MSI_DOORBELL_SVC_VERSION_PREV_MINOR    4    // STATUS 返回 x4 所需的最低次版本
#define MSI_DOORBELL_SVC_VERSION_PREV2_MINOR   5    // STATUS 返回 x5、x6 所需的最低次版本

#define MSI_DOORBELL_SIP_E_INVALID_PARAM  (-2)  // 门铃块、INTID、槽数或掩码被拒绝
#define MSI_DOORBELL_SIP_E_NO_GIC_MBI     (-3)  // GICD_TYPER.MBIS 为 0
#define MSI_DOORBELL_SIP_E_DEVICE_ERROR   (-4)  // 重映射读回不符、PMU1SGRF CRC 出错、SRAM 区 7 不是安全区，或 SYSMEM 防火墙与 BL31 初始化时不符
#define MSI_DOORBELL_SIP_E_DENIED         (-5)  // 已 SEAL，或 INTID、掩码与第一次 START 不同
#define MSI_DOORBELL_SIP_E_TIMEOUT        (-6)  // START：MCU 未报告运行，或启动前没能停止；STOP：见上文

//
// STATUS 的 x1 bit15:0（ABI，TF-A 中为 MSI_DB_STATUS_*）。
//
#define MSI_DOORBELL_TFA_RUNNING           BIT0   // 已启动，未停止
#define MSI_DOORBELL_TFA_SEALED            BIT1
#define MSI_DOORBELL_TFA_LATCHED           BIT2   // 参数已锁存
#define MSI_DOORBELL_TFA_BROKEN            BIT3   // BL31 初始化时重映射读回不符
#define MSI_DOORBELL_TFA_STOP_UNCONFIRMED  BIT4   // 上一次停止没有复位 MCU
#define MSI_DOORBELL_TFA_RESUME_FAILED     BIT5   // 某次恢复没能重新启动 MCU
#define MSI_DOORBELL_TFA_SRAM_CHECKED      BIT6   // BL31 初始化之后已读回 SRAM 区 7（TF-A 调试版）
#define MSI_DOORBELL_TFA_SRAM_CHANGED      BIT7   // BL31 初始化之后，某次读回发现区 7 被改动
#define MSI_DOORBELL_TFA_CRC_RESET         BIT8   // BL31 初始化时 CRU_GLB_RST_ST bit8 为 1：某次全局复位由 PMU1SGRF CRC 校验触发，可能早于上一次复位
#define MSI_DOORBELL_TFA_RST_HOLD          BIT9   // 清除 PMU1GRF_SOC_CON7 中 MCU 的复位保持位后读回仍有位置位
#define MSI_DOORBELL_TFA_SRAM_PREV_CHECKED BIT10  // BL31 初始化时读回了上一次启动留下的区 7（TF-A 调试版）
#define MSI_DOORBELL_TFA_SRAM_PREV_CHANGED BIT11  // 该读回发现区 7 被改动
#define MSI_DOORBELL_TFA_SRAM_INSECURE     BIT12  // 某次系统恢复时 SYSMEM 防火墙或 MCU 重映射与 BL31 初始化时不符，写回后仍不符或没能保持 MCU 复位
#define MSI_DOORBELL_TFA_SRAM_PREV_TEST    BIT13  // 上一次启动的读回中测试字 0xFF0FF040 不为 0
#define MSI_DOORBELL_TFA_FW_MISMATCH       BIT14  // 某次 START 或系统恢复时 SYSMEM 防火墙与 BL31 初始化时的读回不符

//
// 门铃块（ABI）。第 0 页是 MCU 写入的状态字。槽 i 是第 i + 1 页，门铃字在页
// 内 0x40，与 GICv2m Frame 的 MSI_SETSPI_NS 寄存器位置相同。
//
#define MSI_DOORBELL_BLOCK_SIZE        0x40000
#define MSI_DOORBELL_SLOT_STRIDE       0x1000
#define MSI_DOORBELL_SLOT_DOORBELL     0x40
#define MSI_DOORBELL_MAX_SLOTS         63
#define MSI_DOORBELL_SLOT_FRAME(Slot)  (MSI_DOORBELL_SLOT_STRIDE * ((Slot) + 1))

#define MSI_DOORBELL_ST_SIGNATURE  0x00         // 运行后为 MSI_DOORBELL_SIGNATURE
#define MSI_DOORBELL_ST_VERSION    0x04
#define MSI_DOORBELL_ST_HEARTBEAT  0x08         // 每扫描一轮全部槽加 1
#define MSI_DOORBELL_ST_FORWARDED  0x0C         // 已产生的 SPI 次数
#define MSI_DOORBELL_ST_REFUSED    0x10         // 丢弃的门铃：INTID 不属于非安全组 1
#define MSI_DOORBELL_ST_FLAGS      0x14         // BIT0：MCU 访问 GICD 为安全访问
#define MSI_DOORBELL_ST_FAULT      0x28         // MCU 故障后为压栈的 PC | 1

#define MSI_DOORBELL_SIGNATURE  0x4244534D      // "MSDB"，MCU 按请求停止时清除
#define MSI_DOORBELL_VERSION    2

//
// 门铃块的地址固定（ABI：TF-A 拒绝其它地址），每次启动的 GIC MSI Frame 都
// 相同：从休眠恢复的 OS 保留它写入设备的 MSI 地址。门铃块紧邻 GIC ITS 垫片
// 内存（ITS_SHIM_BASE）之下，位于 OP-TEE 以下的 RAM 中，按 MCU 地址重映射的
// 64 KB 粒度对齐。
//
#define MSI_DOORBELL_BLOCK_BASE  0x07FC0000

//
// SPI：INTID 456～511 在 TRM 中断表中为保留；Radxa ROCK 5T 的 HDMI-RX 使用
// 468，因此排除 468（其他 RK3588 板卡须按原理图或 DTS 核对）。
//
#define MSI_DOORBELL_FIRST_INTID  456
#define MSI_DOORBELL_SLOT_COUNT   56
#define MSI_DOORBELL_SKIP_INTID   468

//
// 易失变量 MsiDoorbellStatus（gRK3588DxeFormSetGuid），设置项 AcpiMsiDoorbell
// 在本次启动开启门铃时发布。
//
#define MSI_DOORBELL_STATUS_ACTIVE         1    // MADT 中已有 Frame
#define MSI_DOORBELL_STATUS_ITS_SHIM       2    // 本次启动开启了 GIC ITS 垫片
#define MSI_DOORBELL_STATUS_NO_GIC_MBI     3    // GICD_TYPER：没有 MBIS，或这些 SPI 未实现
#define MSI_DOORBELL_STATUS_NO_MEMORY      4    // 门铃块无法分配，Detail 见 MSI_DOORBELL_DETAIL_EFI_ERROR
#define MSI_DOORBELL_STATUS_SIP_ERROR      5    // START 失败，Detail 为其返回值
#define MSI_DOORBELL_STATUS_NO_HEARTBEAT   6    // MCU 未运行，Detail 为 1（无签名）或 2（心跳不增长）
#define MSI_DOORBELL_STATUS_SELF_TEST      7    // Detail = 步骤 << 16 | 槽号
#define MSI_DOORBELL_STATUS_MADT_ERROR     8    // MADT 无法更新，Detail 见 MSI_DOORBELL_DETAIL_EFI_ERROR
#define MSI_DOORBELL_STATUS_BAD_CONFIG     9    // MADT 已有 GIC MSI Frame 或 GIC ITS 结构
#define MSI_DOORBELL_STATUS_NO_SERVICE     10   // VERSION 失败或低于 1.1，Detail 为其返回值
#define MSI_DOORBELL_STATUS_NOT_PERSISTED  11   // Next boot only：改动无法先写入存储介质，Detail 见 MSI_DOORBELL_DETAIL_EFI_ERROR

//
// Detail 为 EFI_STATUS 时：错误状态记为本位 | (Status & ~MAX_BIT)，即保留错
// 误类别与错误码，以本位区分错误与警告。
//
#define MSI_DOORBELL_DETAIL_EFI_ERROR  BIT31

#define MSI_DOORBELL_TEST_NOT_CLEARED  1        // 门铃字没有被写回 0
#define MSI_DOORBELL_TEST_NOT_PENDING  2        // SPI 没有挂起
#define MSI_DOORBELL_TEST_REFUSED      3        // MCU 拒绝了该 INTID

//
// TfaResult：没有发出 STATUS（服务版本低于 1.2，或不含本服务）。TF-A 仅返回
// 0 或负数。
//
#define MSI_DOORBELL_TFA_NOT_QUERIED  1

//
// 结构体当前总长度为 80 字节（各字段固定偏移如下）；读取方按变量实际长度向后
// 兼容判断可用字段：至少 40 字节含 Status..SealResult，至少 64 字节另含
// TfaResult..Sram7First，至少 72 字节另含 Sram7PrevFirst，80 字节完整包含
// Sram7PrevChanged、Sram7PrevTest 与 Reserved。
//
typedef struct {
  UINT32    Status;                             // MSI_DOORBELL_STATUS_*
  UINT32    Detail;
  UINT64    BlockBase;
  UINT32    FirstIntid;
  UINT32    FrameCount;                         // 加入 MADT 的 GIC MSI Frame 数
  UINT32    McuFlags;                           // MSI_DOORBELL_ST_FLAGS
  UINT32    McuFault;                           // MSI_DOORBELL_ST_FAULT
  INT32     StopResult;                         // 某步失败后 STOP 的返回值，未发出时为 0；不为 0 时门铃块保持预留
  INT32     SealResult;                         // SEAL 的返回值
  INT32     TfaResult;                          // SEAL 之后 STATUS 的返回值，或 MSI_DOORBELL_TFA_NOT_QUERIED
  UINT32    TfaFlags;                           // MSI_DOORBELL_TFA_*
  UINT32    StopTimeouts;
  UINT32    IdleTimeouts;
  UINT32    Sram7Changed;                       // 本次启动中读回 SRAM 区 7 时不符的字数，取法见 STATUS
  UINT32    Sram7First;                         // 其中第一个字的地址
  UINT32    Sram7PrevFirst;                     // 上一次启动留下的区 7 中第一个不符的字的地址（STATUS 的 x4）
  UINT32    Sram7PrevChanged;                   // 同一次读回中不符的字数（STATUS 的 x5）
  UINT32    Sram7PrevTest;                      // 同一次读回时测试字 0xFF0FF040 的值（STATUS 的 x6）
  UINT32    Reserved;                           // 0；BlockBase 为 UINT64，结构按 8 字节对齐，长度补足为 80
} MSI_DOORBELL_STATUS_DATA;

#define MSI_DOORBELL_STATUS_SIZE_V1  40         // 到 SealResult 为止
#define MSI_DOORBELL_STATUS_SIZE     sizeof (MSI_DOORBELL_STATUS_DATA)  // 当前完整布局（80 字节）

#endif // MSI_DOORBELL_H_
