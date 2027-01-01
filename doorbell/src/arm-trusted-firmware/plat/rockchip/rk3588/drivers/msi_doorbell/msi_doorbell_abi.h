/*
 * Copyright (c) 2026, Meari
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * 由 PMU Cortex-M0 转发的 MSI 门铃：EL3 服务（msi_doorbell.c）、MCU 固件
 * （m0/doorbell.c）与非安全世界调用方（edk2-rockchip RK3588 的
 * Include/MsiDoorbell.h，其中保存标为 "ABI" 的取值的副本）共用的布局。
 *
 * 门铃块位于非安全 DRAM 中的固定地址，由非安全世界预留。第 0 页是 MCU 写入
 * 的状态字。槽 i 是第 i + 1 页，按 GICv2m MSI Frame 的布局使用：门铃字在页
 * 内 0x40（MSI_SETSPI_NS），因此该页可以作为仅含一个 SPI 的 GIC MSI Frame
 * 描述给 OS。MCU 读到非 0 的门铃字时，先把门铃字写回 0，再经
 * GICD_SETSPI_NSR 产生 SPI (first_intid + i)。
 *
 * 本头文件须同时是 AArch64（TF-A）与 Armv6-M 下合法的 C。
 */

#ifndef MSI_DOORBELL_ABI_H
#define MSI_DOORBELL_ABI_H

/*
 * RK_SIP_MSI_DOORBELL_VERSION（ABI）：bit[31:16] 为主版本，bit[15:0] 为次版本。
 * 当前 ABI 版本为 1.5（0x00010005U），包含 VERSION、START、STOP、SEAL 与
 * STATUS（x0～x6）。
 */
#define MSI_DB_SVC_VERSION		0x00010005U

/*
 * RK_SIP_MSI_DOORBELL_STATUS（ABI）：x0 = RK_SIP_E_SUCCESS，且
 *  x1 = bit[15:0] 为 MSI_DB_STATUS_* 标志；bit[31:16] 为本次启动中读回 SRAM
 *       区 7 时不符的字数：取最近一次发现不符的读回，从未不符时取最近一次读
 *       回（调试版；区 7 中待查的字少于 64 K 个）
 *  x2 = bit[15:0] 为停止超时次数，bit[31:16] 为总线空闲超时次数，均自 BL31
 *       初始化起计，到 0xffff 封顶
 *  x3 = 同一次读回中第一个不符的字的地址，没有不符时为 0
 *  x4 = BL31 初始化时读回上一次启动留下的区 7，第一个不符的字的地址；没有
 *       不符或没有读回时为 0（调试版）
 *  x5 = 同一次读回中不符的字数，没有读回时为 0（调试版）
 *  x6 = 同一次读回时测试字 0xFF0FF040 的值，没有读回时为 0（调试版）。测试
 *       字位于调试版 BL31 初始化时清零的空闲区，未被外部写入时为 0；单独报告
 *       该值与不符字数，避免更低地址的改动在 x4 中掩盖该字。
 */
#define MSI_DB_STATUS_RUNNING		0x0001U	/* 已启动，未停止 */
#define MSI_DB_STATUS_SEALED		0x0002U
#define MSI_DB_STATUS_LATCHED		0x0004U	/* 参数已锁存 */
#define MSI_DB_STATUS_BROKEN		0x0008U	/* 重映射读回不符 */
/* 上一次停止没有复位 MCU（未确认其已停机） */
#define MSI_DB_STATUS_STOP_UNCONFIRMED	0x0010U
/* 自 BL31 初始化起，某次恢复没能重新启动 MCU */
#define MSI_DB_STATUS_RESUME_FAILED	0x0020U
/* BL31 初始化之后已读回区 7（调试版） */
#define MSI_DB_STATUS_SRAM_CHECKED	0x0040U
/* BL31 初始化之后，某次读回发现区 7 被改动 */
#define MSI_DB_STATUS_SRAM_CHANGED	0x0080U
/*
 * BL31 初始化时 CRU_GLB_RST_ST bit8 为 1：某次全局复位由 PMU1SGRF 的 CRC 校验
 * 出错触发。该位的清除方法没有记载，TF-A 不清除它，它可能保留更早的复位原因。
 */
#define MSI_DB_STATUS_CRC_RESET		0x0100U
/* 清除 PMU1GRF_SOC_CON7 中 MCU 的复位保持位（bit0、bit4）之后，读回仍有位置位 */
#define MSI_DB_STATUS_RST_HOLD		0x0200U
/* BL31 初始化时读回了上一次启动留下的区 7（调试版） */
#define MSI_DB_STATUS_SRAM_PREV_CHECKED	0x0400U
/* 该读回发现区 7 被改动（调试版） */
#define MSI_DB_STATUS_SRAM_PREV_CHANGED	0x0800U
/*
 * 某次系统恢复时，SYSMEM 防火墙或 MCU 的取指、SRAM 重映射与 BL31 初始化时的
 * 读回不符，且写回之后读回仍不符，或写回之前没能保持 MCU 复位。此后恢复不再
 * 启动 MCU；没能保持复位时，MCU 停在魔数已清除的状态，不在复位中。两项都相
 * 符时，没能保持复位不置本标志。
 */
#define MSI_DB_STATUS_SRAM_INSECURE	0x1000U
/* 上一次启动的读回中测试字 0xFF0FF040 不为 0（调试版） */
#define MSI_DB_STATUS_SRAM_PREV_TEST	0x2000U
/*
 * 自 BL31 初始化起，某次 START 或系统恢复时 SYSMEM 防火墙与 BL31 初始化时的
 * 读回不符。START 因此返回 RK_SIP_E_DEVICE_ERROR；恢复时整组写回，写回后的
 * 结果见 MSI_DB_STATUS_SRAM_INSECURE。
 */
#define MSI_DB_STATUS_FW_MISMATCH	0x4000U

/*
 * 门铃块（ABI）。地址固定：START 拒绝其它地址，MCU 仅写这 256 KB。按 MCU
 * 地址重映射的 64 KB 粒度对齐，位于 4 GB 以下。
 */
#define MSI_DB_BLOCK_BASE		0x07fc0000U
#define MSI_DB_BLOCK_SIZE		0x40000U
#define MSI_DB_BLOCK_ALIGN		0x10000U	/* MCU 重映射粒度 */
#define MSI_DB_SLOT_STRIDE		0x1000U
#define MSI_DB_SLOT_DOORBELL		0x40U		/* MSI_SETSPI_NS */
#define MSI_DB_MAX_SLOTS		63U
#define MSI_DB_SLOT_FRAME(i)		(MSI_DB_SLOT_STRIDE * ((i) + 1U))
#define MSI_DB_SLOT_DB(i)		(MSI_DB_SLOT_FRAME(i) + MSI_DB_SLOT_DOORBELL)

/* 状态页，偏移相对于门铃块基址（ABI） */
#define MSI_DB_ST_SIGNATURE		0x00U	/* 运行时为 MSI_DB_SIGNATURE */
#define MSI_DB_ST_VERSION		0x04U
#define MSI_DB_ST_HEARTBEAT		0x08U	/* 每扫描一轮全部槽加 1 */
#define MSI_DB_ST_FORWARDED		0x0cU	/* 已产生的 SPI 次数 */
#define MSI_DB_ST_REFUSED		0x10U	/* 丢弃的门铃，见下文 */
#define MSI_DB_ST_FLAGS			0x14U	/* MSI_DB_FLAG_* */
#define MSI_DB_ST_FIRST_INTID		0x18U
#define MSI_DB_ST_SLOT_COUNT		0x1cU
#define MSI_DB_ST_MASK_LO		0x20U
#define MSI_DB_ST_MASK_HI		0x24U
#define MSI_DB_ST_FAULT			0x28U	/* HardFault 后为压栈的 PC | 1 */

/* MCU 服务门铃块期间置位，按请求停止时清除 */
#define MSI_DB_SIGNATURE		0x4244534dU	/* "MSDB" */
#define MSI_DB_VERSION			2U

/*
 * MCU 访问 GICD 时为安全访问（GICD_CTLR 的 bit5 读出 ARE_NS）。安全访问写
 * GICD_SETSPI_NSR 能使任何 SPI 挂起，因此这时 MCU 在每次写入前检查该 INTID
 * 仍属于非安全组 1，否则计入拒绝次数。非安全写入影响不了安全 SPI（GICv3
 * 架构，GICD_SETSPI_NSR）。
 */
#define MSI_DB_FLAG_SECURE_GICD		0x1U

/*
 * 参数，位于安全 SRAM 中 MCU 向量表之后。EL3 在 MCU 保持复位时写入参数，魔
 * 数最后写；停止 MCU 时先清除魔数，再保持复位。MCU 在启动时与每轮扫描前检
 * 查魔数：魔数无效时停机，既不访问门铃块，也不访问 GICD。
 *
 * 镜像（向量表、参数、代码）不超过 4 KB，大小是 4 字节的整数倍，且结束于参
 * 数区之后：m0/doorbell.ld 按此链接，m0_fw.S 在嵌入时再检查一次二进制。
 */
#define MSI_DB_M0_PARAM_OFFSET		0x40U
#define MSI_DB_M0_PARAM_SIZE		0x30U
#define MSI_DB_M0_IMAGE_MAX		0x1000U
#define MSI_DB_PARAM_MAGIC		0x5042444dU	/* "MDBP" */

#define MSI_DB_PARAM_MAGIC_OFF		0x00U
#define MSI_DB_PARAM_BLOCK_OFF		0x04U	/* 门铃块的 MCU 地址 */
#define MSI_DB_PARAM_GICD_OFF		0x08U	/* GICD 的 MCU 地址 */
#define MSI_DB_PARAM_FIRST_INTID_OFF	0x0cU
#define MSI_DB_PARAM_SLOT_COUNT_OFF	0x10U
#define MSI_DB_PARAM_MASK_LO_OFF	0x14U
#define MSI_DB_PARAM_MASK_HI_OFF	0x18U
/* MCU 运行时由 EL3 写入：在下一个停止点停止 */
#define MSI_DB_PARAM_STOP_OFF		0x1cU
/*
 * 由 MCU 写入：MSI_DB_STATE_*。后三个值都在 MCU 最终进入 WFI 之前写入，此
 * 后 MCU 不再访问任何地址。
 */
#define MSI_DB_PARAM_STATE_OFF		0x20U

#define MSI_DB_STOP_REQUEST		0x504f5453U	/* "STOP" */
#define MSI_DB_STATE_RUNNING		0x204e5552U	/* "RUN " */
#define MSI_DB_STATE_STOPPED		0x44505453U	/* "STPD"：按请求停止 */
#define MSI_DB_STATE_FAULT		0x544c4146U	/* "FALT"：故障之后 */
#define MSI_DB_STATE_HALTED		0x544c4148U	/* "HALT"：魔数无效 */

/*
 * 镜像经 SRAM 窗口（PMU1SGRF con10，与取指窗口指向同一目标）看到的 MCU 地
 * 址。MCU 经该窗口读停止请求、写状态字。
 */
#define MSI_DB_M0_SRAM_WINDOW		0x20000000U

/* MCU 使用的 GIC Distributor 寄存器 */
#define MSI_DB_GICD_CTLR		0x0000U
#define MSI_DB_GICD_CTLR_ARE_NS		(1U << 5)	/* 仅安全视图 */
#define MSI_DB_GICD_SETSPI_NSR		0x0040U
#define MSI_DB_GICD_IGROUPR		0x0080U
#define MSI_DB_GICD_IGRPMODR		0x0d00U

#endif /* MSI_DOORBELL_ABI_H */
