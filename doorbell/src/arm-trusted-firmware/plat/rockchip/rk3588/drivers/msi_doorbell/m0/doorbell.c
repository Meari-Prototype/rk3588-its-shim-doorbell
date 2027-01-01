/*
 * Copyright (c) 2026, Meari
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * RK3588 PMU Cortex-M0 固件：把 MSI 门铃写入转发为 GIC SPI。
 *
 * EL3（../msi_doorbell.c）把本镜像复制到安全 SYSTEM_SRAM，映射到 MCU 地址
 * 0，在 MSI_DB_M0_PARAM_OFFSET 写入参数，再释放 MCU 的复位。门铃块映射在
 * MCU 的可重映射外设窗口（Device 类型，从不缓存），GIC Distributor 在固定
 * 外设窗口。
 *
 * 对每个启用且门铃字读到非 0 的槽：把门铃字写回 0，等这次写入完成，再产
 * 生 SPI。清零之后落下的设备写入在下一轮扫描时读到，中断不会丢失；在 SPI 被
 * 响应之前落下的多次写入合并为一次中断，与边沿触发的 MSI 相同。
 *
 * 停止点：每轮扫描之前，MCU 检查参数魔数与停止请求。收到停止请求时，MCU 完
 * 成已发出的访问，清除门铃块签名，报告 MSI_DB_STATE_STOPPED，然后停在
 * WFI 中，EL3 此时复位它不会截断传输。魔数无效时，说明 EL3 正在不经停止请
 * 求地停止 MCU，此后非安全世界可能释放门铃块：MCU 报告 MSI_DB_STATE_HALTED，
 * 停在 WFI 中，不访问门铃块。故障之后报告 MSI_DB_STATE_FAULT。EL3 仅在看到
 * 其中一种状态、或在 PMU1GRF_SOC_STS 中看到 MCU 睡眠、halt 或锁定之后才保持
 * 复位。
 *
 * 镜像没有数据段与 bss 段：变量都在寄存器或栈上，故障处理函数重新读取参数。
 */

#include <stdint.h>

#include "../msi_doorbell_abi.h"

_Static_assert(MSI_DB_M0_PARAM_OFFSET == 0x40U, "doorbell.ld reserves the parameters at 0x40");
_Static_assert(MSI_DB_M0_PARAM_SIZE == 0x30U, "doorbell.ld reserves 0x30 bytes of parameters");
_Static_assert(MSI_DB_PARAM_STATE_OFF < MSI_DB_M0_PARAM_SIZE, "parameters out of their area");
_Static_assert(MSI_DB_M0_IMAGE_MAX == 0x1000U, "doorbell.ld limits the image to 0x1000 bytes");

#define REG32(a)	(*(volatile uint32_t *)(uintptr_t)(a))
/* 经取指窗口访问参数（按链接地址） */
#define PARAM(off)	(doorbell_params[(off) / 4U])
/* 经 SRAM 窗口访问同一组字，用于运行期间会改变的字 */
#define PARAM_RW(off)	REG32(MSI_DB_M0_SRAM_WINDOW + MSI_DB_M0_PARAM_OFFSET + (off))

/* doorbell.ld */
extern uint32_t __stack_top;
extern volatile uint32_t doorbell_params[MSI_DB_M0_PARAM_SIZE / 4U];

void doorbell_main(void) __attribute__((noreturn));
void fault_entry(void) __attribute__((naked, noreturn));
void fault_report(const uint32_t *frame) __attribute__((noreturn, used));

static inline void dsb(void)
{
	__asm__ volatile ("dsb" ::: "memory");
}

/*
 * 向 EL3 报告最终状态，然后一直停在 WFI 中。状态字之后不再访问任何地址，
 * 因此 EL3 看到状态字（以及 WFI）之后保持复位，不会截断传输。
 */
static void __attribute__((noreturn)) halt(uint32_t state)
{
	PARAM_RW(MSI_DB_PARAM_STATE_OFF) = state;
	dsb();
	for (;;)
		__asm__ volatile ("wfi");
}

/* 停止点，仅在收到请求时进入。读回签名，确保清除已到达门铃块，再告知 EL3。 */
static void __attribute__((noreturn)) stop(uint32_t block)
{
	REG32(block + MSI_DB_ST_SIGNATURE) = 0U;
	dsb();
	(void)REG32(block + MSI_DB_ST_SIGNATURE);
	dsb();
	halt(MSI_DB_STATE_STOPPED);
}

/* 非安全组 1：GICD_IGROUPR 位为 1，GICD_IGRPMODR 位为 0。 */
static int intid_is_g1ns(uint32_t gicd, uint32_t intid)
{
	uint32_t off = (intid >> 5) << 2;
	uint32_t bit = 1U << (intid & 31U);

	return ((REG32(gicd + MSI_DB_GICD_IGROUPR + off) & bit) != 0U) &&
	       ((REG32(gicd + MSI_DB_GICD_IGRPMODR + off) & bit) == 0U);
}

void doorbell_main(void)
{
	uint32_t block = PARAM(MSI_DB_PARAM_BLOCK_OFF);
	uint32_t gicd = PARAM(MSI_DB_PARAM_GICD_OFF);
	uint32_t first = PARAM(MSI_DB_PARAM_FIRST_INTID_OFF);
	uint32_t count = PARAM(MSI_DB_PARAM_SLOT_COUNT_OFF);
	uint32_t mask_lo = PARAM(MSI_DB_PARAM_MASK_LO_OFF);
	uint32_t mask_hi = PARAM(MSI_DB_PARAM_MASK_HI_OFF);
	uint32_t heartbeat = 0U;
	uint32_t forwarded = 0U;
	uint32_t refused = 0U;
	uint32_t flags = 0U;

	/*
	 * 没有有效参数（第一次 START 之前或停止之后被释放复位）：除状态字外
	 * 不访问任何地址。
	 */
	if ((PARAM(MSI_DB_PARAM_MAGIC_OFF) != MSI_DB_PARAM_MAGIC) ||
	    (count == 0U) || (count > MSI_DB_MAX_SLOTS))
		halt(MSI_DB_STATE_HALTED);

	PARAM_RW(MSI_DB_PARAM_STATE_OFF) = MSI_DB_STATE_RUNNING;

	/* ARE_NS 仅在 GICD_CTLR 的安全视图中出现在 bit5。 */
	if ((REG32(gicd + MSI_DB_GICD_CTLR) & MSI_DB_GICD_CTLR_ARE_NS) != 0U)
		flags |= MSI_DB_FLAG_SECURE_GICD;

	REG32(block + MSI_DB_ST_VERSION) = MSI_DB_VERSION;
	REG32(block + MSI_DB_ST_HEARTBEAT) = 0U;
	REG32(block + MSI_DB_ST_FORWARDED) = 0U;
	REG32(block + MSI_DB_ST_REFUSED) = 0U;
	REG32(block + MSI_DB_ST_FLAGS) = flags;
	REG32(block + MSI_DB_ST_FIRST_INTID) = first;
	REG32(block + MSI_DB_ST_SLOT_COUNT) = count;
	REG32(block + MSI_DB_ST_MASK_LO) = mask_lo;
	REG32(block + MSI_DB_ST_MASK_HI) = mask_hi;
	REG32(block + MSI_DB_ST_FAULT) = 0U;
	dsb();
	REG32(block + MSI_DB_ST_SIGNATURE) = MSI_DB_SIGNATURE;

	for (;;) {
		uint32_t db = block + MSI_DB_SLOT_DB(0U);
		uint32_t intid = first;
		uint32_t mask = mask_lo;
		uint32_t i;

		if (PARAM_RW(MSI_DB_PARAM_MAGIC_OFF) != MSI_DB_PARAM_MAGIC)
			halt(MSI_DB_STATE_HALTED);

		if (PARAM_RW(MSI_DB_PARAM_STOP_OFF) == MSI_DB_STOP_REQUEST)
			stop(block);

		for (i = 0U; i < count; i++, db += MSI_DB_SLOT_STRIDE, intid++) {
			uint32_t enabled;

			if (i == 32U)
				mask = mask_hi;
			enabled = mask & 1U;
			mask >>= 1;

			if ((enabled == 0U) || (REG32(db) == 0U))
				continue;

			/* 先清零，并读回该门铃字，确保清零已到达内存，再产生 SPI。 */
			REG32(db) = 0U;
			dsb();
			(void)REG32(db);
			dsb();

			if (((flags & MSI_DB_FLAG_SECURE_GICD) != 0U) &&
			    !intid_is_g1ns(gicd, intid)) {
				REG32(block + MSI_DB_ST_REFUSED) = ++refused;
				continue;
			}

			REG32(gicd + MSI_DB_GICD_SETSPI_NSR) = intid;
			REG32(block + MSI_DB_ST_FORWARDED) = ++forwarded;
		}

		REG32(block + MSI_DB_ST_HEARTBEAT) = ++heartbeat;
	}
}

/*
 * 参数有效时记录压栈的 PC（置 bit0，使其不为 0），向 EL3 报告故障，然后
 * 停机。
 */
void fault_report(const uint32_t *frame)
{
	if (PARAM(MSI_DB_PARAM_MAGIC_OFF) == MSI_DB_PARAM_MAGIC)
		REG32(PARAM(MSI_DB_PARAM_BLOCK_OFF) + MSI_DB_ST_FAULT) = frame[6] | 1U;
	dsb();
	halt(MSI_DB_STATE_FAULT);
}

void fault_entry(void)
{
	__asm__ volatile ("mov r0, sp\n\t"
			  "bl fault_report\n\t");
}

__attribute__((section(".vectors"), used))
const uintptr_t doorbell_vectors[16] = {
	(uintptr_t)&__stack_top,
	(uintptr_t)doorbell_main,	/* Reset */
	(uintptr_t)fault_entry,		/* NMI */
	(uintptr_t)fault_entry,		/* HardFault */
	0U, 0U, 0U, 0U, 0U, 0U, 0U,
	(uintptr_t)fault_entry,		/* SVCall */
	0U, 0U,
	(uintptr_t)fault_entry,		/* PendSV */
	(uintptr_t)fault_entry,		/* SysTick */
};
