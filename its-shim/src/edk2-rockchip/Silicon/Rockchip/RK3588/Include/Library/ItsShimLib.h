/** @file
 *
 *  RK3588 GIC-600 ITS 的 EL2 垫片。
 *
 *  ITS 与 Redistributor 读写各自的表（命令队列、设备表与集合表、ITT、
 *  LPI 属性表与挂起表）时不窥探 CPU 缓存，因为 SoC 集成 GIC-600 时不支持
 *  ACE/ACE-Lite（Rockchip 勘误 3588001；Linux 中为 ROCKCHIP_ERRATUM_3588001
 *  与 its_enable_rk3588001()）。因此，按 ACPI 的描述把 GIC 设为缓存一致的
 *  OS 无法使用 LPI。
 *
 *  在设置中开启后，垫片常驻 EL2，固件的其余部分与 OS 运行在 EL1。垫片经
 *  stage 2 截获 ITS 控制页与 Redistributor 的 RD_base 页，把各表的基址寄存器
 *  设为 Non-shareable、Non-cacheable。GIC 即将读取 OS 写过的内存时，垫片先把
 *  数据缓存清理到一致点。设计说明见 Library/ItsShimLib/ItsShim-en.md。
 *
 *  Copyright (c) 2026, Meari
 *
 *  SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 **/

#ifndef ITS_SHIM_LIB_H_
#define ITS_SHIM_LIB_H_

//
// 垫片使用的内存：状态、页表与 EL2 栈。这块内存取自 OP-TEE 下方系统 RAM 的顶部，
// DXE 之前没有代码使用。当垫片运行，或保留垫片 panic 的记录时
// （ItsShimMemoryInUse()），内存图把它标为预留。UEFI 固件卷之后 0x700000 处的
// 空隙不可用：U-Boot SPL 把 FIT 中的设备树紧接着放在固件映像之后。
//
#define ITS_SHIM_BASE  0x08000000
#define ITS_SHIM_SIZE  0x00040000

//
// 上一次启动的统计与事件日志的副本（热复位后保留），以及 DXE 驱动读取的其中各项的偏移。
//
#define ITS_SHIM_PREV_STATE_OFFSET   0x30000
#define ITS_SHIM_STATE_PANIC_OFFSET  0x60     // Panic，其后依次为 PanicEsr、PanicElr、PanicFar、PanicCpu

#define ITS_SHIM_VERSION  6

//
// 属于安全世界的内存，布局按 Rk3588Mem.c：开头 2 MB 为 TF-A 及其共享内存，
// 0x8400000 处为 OP-TEE。这些定义由垫片共用，使垫片从不映射、也从不清理这些内存。
//
#define RK3588_TFA_SIZE         0x00200000
#define RK3588_OPTEE_BASE       0x08400000
#define RK3588_OPTEE_SIZE       0x01000000
#define RK3588_MAX_DRAM_BANKS   10

#define RK3588_GIC_ITS0_BASE  0xFE640000
#define RK3588_GIC_ITS1_BASE  0xFE660000

//
// ItsShimMode 变量（UINT8）。位 1:0 选择模式（VarStoreData.h：0 关闭，1 开启，
// 2 仅下次启动）；位 3 增加诊断（设置菜单把 0x09 与 0x0A 作为单独的选项提供）。
// 其他任何取值都不开启垫片。
//
#define ITS_SHIM_MODE_MASK         0x03
#define ITS_SHIM_MODE_PROBE        0x08   // 诊断：GIC-600 错误记录、ITS Trial/Track、看门狗 panic、测试调用
#define ITS_SHIM_MODE_VALID_BITS   (ITS_SHIM_MODE_MASK | ITS_SHIM_MODE_PROBE)

//
// Hypervisor 调用（SMCCC 厂商自定义 hypervisor 服务，快速调用）：把 EL2 代码所在的
// 固件卷设为对 EL1 与 EL0 只读、不可执行。RK3588Dxe 在 ExitBootServices 时调用，
// 此时已没有固件代码从固件卷运行。返回 0；再次调用不产生进一步效果。
//
#define ITS_SHIM_HVC_PROTECT_FIRMWARE  0x86000001

#ifndef __ASSEMBLER__

#define ITS_SHIM_SIGNATURE          SIGNATURE_64 ('R', 'K', 'I', 'T', 'S', 'H', 'I', 'M')
#define ITS_SHIM_SIGNATURE_SKIPPED  SIGNATURE_64 ('R', 'K', 'I', 'T', 'S', 'K', 'I', 'P')
#define ITS_SHIM_SIGNATURE_OFF      SIGNATURE_64 ('R', 'K', 'I', 'T', 'S', 'O', 'F', 'F')

//
// 垫片本次启动运行或不运行的原因：ItsShimInstall() 把它留在垫片内存中，
// ItsShimPublishHob() 经 HOB 传递，RK3588Dxe 把它发布为易失变量 ItsShimStatus
// （ITS_SHIM_STATUS_DATA），OS 在下一次复位之前均可读取。
//
#define ITS_SHIM_STATUS_NOT_RUN       0   // 本次启动未运行 ItsShimInstall()
#define ITS_SHIM_STATUS_ACTIVE        1   // 已安装：固件与 OS 在垫片之下运行于 EL1
#define ITS_SHIM_STATUS_DISABLED      2   // ItsShimMode 为 0 或不存在
#define ITS_SHIM_STATUS_PANIC_SKIP    3   // 上一次启动以垫片 panic 结束（ItsShimLastPanic）
#define ITS_SHIM_STATUS_INVALID_MODE  4   // ItsShimMode 为未定义的值
#define ITS_SHIM_STATUS_MMU_ON        5   // 进入 SEC 时 MMU 已开启
#define ITS_SHIM_STATUS_NOT_EL2       6   // 进入 SEC 时不在 EL2；Detail：CurrentEL
#define ITS_SHIM_STATUS_UNKNOWN_CPU   7   // 启动核的 MPIDR_EL1 不属于任何一个核；Detail：MPIDR_EL1
#define ITS_SHIM_STATUS_CODE_OUTSIDE  8   // 垫片代码不在固件卷内；Detail：垫片代码的地址
#define ITS_SHIM_STATUS_DRAM_BANKS    9   // DDR_MEM ATAG 缺失或不可用
#define ITS_SHIM_STATUS_GIC_PROBE     10  // GIC 不是预期的 GIC-600 配置
#define ITS_SHIM_STATUS_EL2_TABLES    11  // EL2 转换表超出预留空间
#define ITS_SHIM_STATUS_GIC_IN_USE    12  // 某个 ITS 或 LPI 已经使能

#define ITS_SHIM_STATUS_MODE_UNREAD   0xFFFFFFFF   // ITS_SHIM_STATUS_DATA.Mode：未读取 ItsShimMode

typedef struct {
  UINT32    Version;      // ITS_SHIM_VERSION
  UINT32    Status;       // ITS_SHIM_STATUS_*
  UINT32    Mode;         // SEC 读到的 ItsShimMode，或 ITS_SHIM_STATUS_MODE_UNREAD
  UINT32    Reserved;
  UINT64    Detail;       // 含义见 ITS_SHIM_STATUS_*，其他状态为 0
} ITS_SHIM_STATUS_DATA;

/**
  判断一个 ItsShimMode 取值是否开启垫片。

  @param[in]  Mode  ItsShimMode。

  @retval TRUE   Mode 为 1（开启）或 2（仅下次启动），带或不带诊断位。
  @retval FALSE  Mode 为 0，或不是合法取值。
**/
#define ITS_SHIM_MODE_ENABLES(Mode)                     \
  ((((Mode) & ~ITS_SHIM_MODE_VALID_BITS) == 0) &&       \
   ((((Mode) & ITS_SHIM_MODE_MASK) == 1) || (((Mode) & ITS_SHIM_MODE_MASK) == 2)))

//
// SEC 经此 HOB（gRK3588ItsShimHobGuid）向 DXE 驱动报告垫片的情况，
// 每次启动由 ItsShimPublishHob() 建立。
//
#define ITS_SHIM_HOB_ACTIVE   BIT0     // 垫片在 EL2 运行，其内存已预留
#define ITS_SHIM_HOB_SKIPPED  BIT1     // 本次启动跳过：上一次启动以垫片 panic 结束

typedef struct {
  UINT32                  Flags;
  UINT32                  Version;      // ITS_SHIM_VERSION
  UINT64                  Panic;        // 置位 ITS_SHIM_HOB_SKIPPED 时为 panic 原因
                                        // （ItsShimInternal.h 中的 ITS_SHIM_PANIC_*）
  UINT64                  PanicEsr;
  UINT64                  PanicElr;
  UINT64                  PanicFar;
  UINT64                  PanicCpu;     // MPIDR_EL1
  ITS_SHIM_STATUS_DATA    Status;       // 垫片本次启动运行或不运行的原因
} ITS_SHIM_HOB_DATA;

/**
  当设置（"ItsShimMode" 变量）开启垫片时，安装垫片并在 EL1 继续执行。

  须在启动核上、EL2、MMU 关闭时调用一次。安装了垫片时在 EL1 返回；
  否则在进入时的异常级别返回，除垫片内存外不改变任何内容。
**/
VOID
EFIAPI
ItsShimInstall (
  VOID
  );

/**
  判断垫片是否常驻，即本代码是否在垫片之下运行于 EL1。

  仅供 SEC 使用：本函数读取垫片内存，而垫片未运行时 DXE 不映射这块内存。

  @retval TRUE   垫片正在运行。
  @retval FALSE  垫片未运行。
**/
BOOLEAN
EFIAPI
ItsShimIsActive (
  VOID
  );

/**
  判断内存图是否须预留垫片内存。以下两种情况须预留：垫片正在运行；上一次
  启动以垫片 panic 结束、本次启动因此跳过垫片，其记录（位于
  ITS_SHIM_PREV_STATE_OFFSET）保留给 DXE 驱动与 OS 读取。

  与 ItsShimIsActive() 相同，仅供 SEC 使用。
**/
BOOLEAN
EFIAPI
ItsShimMemoryInUse (
  VOID
  );

/**
  为 DXE 驱动建立 ITS_SHIM_HOB_DATA HOB。供 SEC 使用，须在 HOB 列表建立之后、
  MMU 开启之前调用（Rk3588Mem.c）。每次启动仅调用一次：本函数读取
  ItsShimInstall() 留下的状态后将其清除。
**/
VOID
EFIAPI
ItsShimPublishHob (
  VOID
  );

#endif // __ASSEMBLER__

#endif // ITS_SHIM_LIB_H_
