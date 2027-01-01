/*
 * Copyright (c) 2026, Meari
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * 由 PMU Cortex-M0 转发的 MSI 门铃。
 *
 * PCIe 写入能到达 DRAM 与 SYSTEM_SRAM，无法到达 GIC 的寄存器；GIC ITS 又必须
 * 有常驻 EL2 的垫片才能使用（Rockchip 勘误 3588001）。因此由非安全世界在
 * DRAM 中预留门铃块，把每个门铃作为仅含一个 SPI 的 GIC MSI Frame 描述给 OS；
 * PMU 的 MCU 轮询门铃字，经 GICD_SETSPI_NSR 产生 SPI（布局见
 * msi_doorbell_abi.h）。
 *
 * MCU 的地址重映射（PMU1SGRF）仅能在 EL3 配置，因此非安全世界经
 * RK_SIP_MSI_DOORBELL_START 与 RK_SIP_MSI_DOORBELL_STOP 请求启动与停止。
 * 启动固件作出门铃决定之后、运行任何第三方代码之前发出
 * RK_SIP_MSI_DOORBELL_SEAL：此后直到 BL31 重新初始化（冷启动或系统复位），
 * START 一律被拒绝，OS 与 hypervisor 都不能让 MCU 写固件没有预留的内存。
 * STOP 始终允许。系统挂起与恢复仍会停止并重新启动原先在运行的 MCU。
 * RK_SIP_MSI_DOORBELL_STATUS 报告本服务的状态与错误计数。运行时日志仅在
 * RK3588_MSI_DOORBELL_RUNTIME_LOG=1 时输出（platform.mk），启动固件把查询
 * 结果记录下来。
 *
 * 停机：MCU 停在 WFI 循环中，不再访问门铃块与 GICD（m0/doorbell.c 的 halt()）。
 *
 * MCU 的时钟与复位在 PMU1CRU 中，本实现按非安全可写处理（TRM 把 PMU1SCRU
 * 列为安全 PMU 系统的 CRU，把 PMU1CRU 列为 PMU 系统的 CRU；Linux 管理
 * PMU1CRU 的门控）：非安全世界可以随时关闭、降低 MCU 的时钟，复位 MCU，或者
 * 释放其复位。因此：
 *  - BL31 初始化时把参数无效的 MCU 镜像复制到 SRAM，并把 MCU 的取指窗口与
 *    SRAM 窗口指向它。此后、第一次 START 之前被释放的 MCU 立即停机，不会从
 *    重映射寄存器复位后指向的未知位置取指。
 *  - 每次停止都先清除参数魔数，再保持复位；MCU 在启动时与每轮扫描前检查魔
 *    数。停止之后被释放的 MCU 立即停机，不访问门铃块。
 *  - 每次停止都先把 MCU 的时钟恢复为已知值，并且仅在 MCU 报告已进入 WFI
 *    （或显示为睡眠、halt、锁定）、其总线接口没有挂起的传输之后才保持复位。
 *    限时内无法确认时，不复位 MCU，停止失败：调用方须继续预留门铃块。
 *  - BL31 初始化时与软复位前清除 PMU1GRF_SOC_CON7 中 MCU 的复位保持位，经
 *    PSCI SYSTEM_RESET 的全局复位因此复位 MCU。限制：非安全世界在清除之后
 *    重新置位时，MCU 仍不被复位。
 *
 * MCU 镜像由 m0/ 与本 BL31 一同编译，在 SYSTEM_SRAM 的最后 64 KB 运行，
 * SRAM 防火墙把该区设为安全区（secure.c，区 7）。每次装入前检查它仍是安全区，
 * 且 SYSMEM 防火墙与 BL31 初始化时的读回相符；系统恢复时比对 SYSMEM 防火墙的
 * 全部寄存器与 MCU 的取指、SRAM 重映射，两者分别处理：防火墙不符时整组写回，
 * 重映射不符时重写重映射。恢复时写回的是 BL31 初始化时的读回，安全负载此后
 * 对防火墙的设置会被覆盖，因此本服务要求 SPD=none（platform.mk）。门铃块位于
 * 固定地址 MSI_DB_BLOCK_BASE；MCU 会写门铃块，START 检查它是
 * 非安全 DRAM，且不与任何 DDR 防火墙区重叠。第一次成功的 START 的参数被锁
 * 存，此后的 START 必须给出相同的参数。
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <arch_helpers.h>
#include <common/debug.h>
#include <common/runtime_svc.h>
#include <drivers/arm/gic_common.h>
#include <drivers/arm/gicv3.h>
#include <drivers/delay_timer.h>
#include <lib/cassert.h>
#include <lib/mmio.h>
#include <lib/spinlock.h>
#include <lib/utils_def.h>

#include <plat_private.h>
#include <platform_def.h>
#include <rockchip_sip_svc.h>
#include <secure.h>
#include <soc.h>

#include "msi_doorbell.h"
#include "msi_doorbell_abi.h"

/* MCU 镜像，由 m0/ 编译（m0_fw.S 检查其大小） */
extern const uint8_t rk3588_m0_doorbell_bin[];
extern const uint8_t rk3588_m0_doorbell_bin_end[];

/*
 * PMU1CRU：PMU MCU 的时钟（GATE_CON00：hclk_pmu_cm0_root_i、
 * hclk_pmu_cm0_root、hclk_pmu_cm0_biu、fclk_pmu_cm0_core、clk_pmu_cm0_rtc；
 * 位为 1 时关闭时钟）与复位（SOFTRST_CON00：hresetn_pmu_cm0_biu、
 * fresetn_pmu_cm0_core；位为 1 时保持复位）。上电后内核保持复位。
 */
#define PMU_CM0_CLK_GATES	(BIT_32(8) | BIT_32(9) | BIT_32(12) |	\
				 BIT_32(13) | BIT_32(15))
#define PMU_CM0_SRST_BIU	12U
#define PMU_CM0_SRST_CORE	13U

/*
 * PMU1CRU：MCU（及其总线接口）的时钟，每次停止与装入前恢复为 TRM 的复位值：
 *  - CLKSEL_CON01[11:10] hclk_pmu_cm0_root_i_sel：0 选择
 *    clk_matrix_pmu1_400m_src。该时钟及其分频还供给 PMU1 的其它时钟，不改。
 *  - AUTOCS_HCLK_PMU_CM0_ROOT_I_CON1（带写使能位）：0 关闭空闲时自动切换到
 *    低频的功能。CON0 是其阈值。
 * TF-A 在别处不设置这些寄存器；Linux 把该选择器注册为关键时钟
 * hclk_pmu_cm0_root 的父时钟选择，不改它。
 */
#define PMU_CM0_ROOT_SEL_SHIFT		10U
#define PMU_CM0_ROOT_SEL_MASK		0x3U
#define PMU_CM0_ROOT_SEL_400M		0x0U
#define PMU1CRU_AUTOCS_CM0_CON0		0x0d00U
#define PMU1CRU_AUTOCS_CM0_CON0_RESET	0x00200004U
#define PMU1CRU_AUTOCS_CM0_CON1		0x0d04U

/*
 * PMU1GRF 状态：BIU_STS bit0（pmu_mcu_nopendingtrans）为 1 表示 MCU 的总线
 * 接口没有挂起的传输；SOC_STS bit12（pmu1sgrf_crc_chk_rst_req）在 PMU1SGRF
 * 的 CRC 校验出错时置位；PMU_MCU_STOP_MSK（soc.h）含 MCU 的 halt 位（bit7）与
 * 睡眠位（bit9、bit10）。SOC_STS bit8（pmu_mcu_lockup，TRM PMU1GRF_SOC_STS）
 * 为 1 表示 MCU 处于锁定（lockup）状态：Cortex-M0 在 HardFault 处理中再次出
 * 错时进入该状态，不再执行指令，直到复位。
 */
#define PMU1GRF_BIU_STS			0x54
#define PMU1GRF_MCU_NOPENDINGTRANS	BIT_32(0)
#define PMU1GRF_MCU_LOCKUP		BIT_32(8)
#define PMU1GRF_PMU1SGRF_CRC_RST_REQ	BIT_32(12)
/* MCU 不再执行指令的状态：halt、锁定、睡眠、深度睡眠 */
#define PMU1GRF_MCU_HALTED_MSK		(PMU_MCU_STOP_MSK | PMU1GRF_MCU_LOCKUP)

/*
 * PMU1GRF_SOC_CON7：各模块在全局复位中的复位保持位，位为 1 时该模块不随全局
 * 复位而复位；高 16 位为写使能（TRM PMU1GRF_SOC_CON7）。与 MCU 有关的两位：
 * bit0 fresetn_pmu_mcu_hold_ena（内核）、bit4 hresetn_pmu_mcu_biu_hold_ena
 * （总线接口）。soc.c 置位的 bit12、bit13（pmu1_grf、pmu1_ioc）不改。
 */
#define PMU1GRF_SOC_CON7_MCU_HOLD	(BIT_32(0) | BIT_32(4))

/*
 * CRU_GLB_RST_ST（soc.h）bit8 glbrst_pmusgrf_crc_chk_rst：全局复位由
 * PMU1SGRF 的 CRC 校验触发（TRM CRU_GLBRST_ST）。soc.c 向 CRU_GLB_RST_CON
 * 写 0xffdf，打开了这一复位源。
 *
 * 本服务只读该寄存器，不清除。TRM 把各位标为 RW，复位值 0，没有写使能位，
 * 也没有写 1 清除的说明；同一 TF-A 中 RK3576 的 clear_glb_reset_status()
 * （rk3576/drivers/soc/soc.c）却先把 pclk_bus_root 切到 24 MHz，再向同一偏
 * 移写 0xffff 清除。两者不一致，RK3588 上的清除方法无法确定：按 RW 做的读-
 * 改-写，在写 1 清除的实现上会同时清除其它复位原因位。因此该位可能保留更早
 * 的某次全局复位的原因。
 */
#define CRU_GLB_RST_ST_PMUSGRF_CRC	BIT_32(8)

/*
 * PMU1SGRF：PMU MCU 的地址重映射，值为目标地址的高 16 位（64 KB 粒度），在
 * MCU 下一次复位时生效。这些寄存器可能在全局复位后保持原值（soc.c 保持
 * PMU1SGRF 的复位），因此 BL31 初始化与每次启动都重写并读回。
 */
#define PMU1SGRF_MCU_CODE_REMAP	PMU1SGRF_SOC_CON(9)	/* MCU 0x00000000 */
#define PMU1SGRF_MCU_SRAM_REMAP	PMU1SGRF_SOC_CON(10)	/* MCU 0x20000000 */
#define PMU1SGRF_MCU_PERI_REMAP	PMU1SGRF_SOC_CON(12)	/* MCU 0xa0000000 */

/* MCU 的地址窗口 */
#define MCU_PERI_FIXED_BASE	0x40000000U	/* 固定映射到 0xf0000000 */
#define MCU_PERI_FIXED_TARGET	0xf0000000U
#define MCU_PERI_REMAP_BASE	0xa0000000U	/* PMU1SGRF_MCU_PERI_REMAP */

/*
 * MCU 镜像：SYSTEM_SRAM 的最后 64 KB，secure.c 以 SRAM 防火墙区 7 把它设为
 * 安全区（960 KB～1024 KB，单位 4 KB）。
 */
#define MSI_DB_SRAM_RGN_BASE_KB	960U
#define MSI_DB_SRAM_RGN_TOP_KB	1024U
#define MSI_DB_SRAM_RGN		7U
#define MSI_DB_SRAM_RGN_MASK	0x00ff00ffU	/* 上界与下界字段 */
#define MSI_DB_M0_SRAM_BASE	(SRAM_BASE + SIZE_K(MSI_DB_SRAM_RGN_BASE_KB))
#define MSI_DB_M0_SRAM_SIZE	SIZE_K(MSI_DB_SRAM_RGN_TOP_KB - MSI_DB_SRAM_RGN_BASE_KB)
#define MSI_DB_M0_STACK_SIZE	SIZE_K(1)	/* 区 7 顶端（doorbell.ld） */
/* MCU 的取指窗口与 SRAM 窗口（con9、con10）的取值：区 7 起点的高 16 位 */
#define MSI_DB_M0_REMAP		((uint32_t)(MSI_DB_M0_SRAM_BASE >> 16) & 0xffffU)

/*
 * SYSMEM 防火墙的寄存器：区 RGN(0..7)、主设备权限 MST(0..42) 与使能 CON，偏移
 * 与个数取自 secure.h 的 FIREWALL_SYSMEM_*。按此顺序保存与写回，与 pmu.c 的
 * dsu_restore_early() 写回 DSU 防火墙的顺序（RGN、MST、CON）相同。
 */
#define MSI_DB_FW_RGNS		((unsigned int)FIREWALL_SYSMEM_RGN_CNT)
#define MSI_DB_FW_MSTS		((unsigned int)FIREWALL_SYSMEM_MST_CNT)
#define MSI_DB_FW_REGS		(MSI_DB_FW_RGNS + MSI_DB_FW_MSTS + 1U)

/* m0_fw.S 按同样的取值检查镜像。 */
CASSERT(MSI_DB_M0_IMAGE_MAX == 0x1000U, assert_msi_db_m0_image_max);
CASSERT((MSI_DB_M0_PARAM_OFFSET + MSI_DB_M0_PARAM_SIZE) == 0x70U,
	assert_msi_db_m0_param_end);
CASSERT(MSI_DB_M0_IMAGE_MAX <= (MSI_DB_M0_SRAM_SIZE - MSI_DB_M0_STACK_SIZE),
	assert_msi_db_m0_image_fits);

#define MSI_DB_RUN_TIMEOUT_US	10000U	/* 等 MCU 报告运行 */
#define MSI_DB_STOP_TIMEOUT_US	5000U	/* 等 MCU 到达停止点 */
#define MSI_DB_HALT_TIMEOUT_US	5000U	/* 魔数清除后等 MCU 停机 */
#define MSI_DB_WFI_SETTLE_US	10U	/* 从最终状态字到 WFI */
#define MSI_DB_IDLE_TIMEOUT_US	100U	/* 等总线接口空闲 */
#define MSI_DB_BIU_RELEASE_US	5U	/* 先释放总线接口，隔多久再释放内核 */
/* 系统复位时等锁的上限：长于任何 SiP 调用的持锁时间 */
#define MSI_DB_LOCK_TIMEOUT_US	50000U

/*
 * 门铃块位于 BL31 与 2 MB 以下固件的上方，低于 0xf0000000 起的 MMIO 区
 * （MCU 的重映射仅能到达前 4 GB）。按这两个界限，固定基址加块大小不会回绕。
 */
#define MSI_DB_DRAM_MIN		ULL(0x200000)
#define MSI_DB_DRAM_LIMIT	ULL(0xf0000000)

CASSERT((MSI_DB_BLOCK_BASE % MSI_DB_BLOCK_ALIGN) == 0U,
	assert_msi_db_block_alignment);
CASSERT((MSI_DB_BLOCK_BASE >= MSI_DB_DRAM_MIN) &&
	(MSI_DB_BLOCK_BASE <= (MSI_DB_DRAM_LIMIT - MSI_DB_BLOCK_SIZE)),
	assert_msi_db_block_range);
CASSERT(MSI_DB_SLOT_FRAME(MSI_DB_MAX_SLOTS) <= MSI_DB_BLOCK_SIZE,
	assert_msi_db_slots_in_block);

/* DDR 防火墙区：下界与上界，单位 MB（见 secure.h 的 RG_MAP_SECURE()） */
#define FW_RGN_BASE_MB(r)	((uint64_t)((r) & 0x7fffU))
#define FW_RGN_TOP_MB(r)	((uint64_t)(((r) >> 16) & 0x7fffU) + 1U)

#define GICD_TYPER_MBIS		BIT_32(16)

static struct {
	/* INTID 与槽，由第一次成功的 START 锁存 */
	uint64_t mask;
	uint32_t first_intid;
	uint32_t slot_count;
	bool latched;
	/* 由 START 启动，且未被 STOP 停止 */
	bool running;
	/* 已收到 SEAL：直到 BL31 重新初始化，START 一律被拒绝 */
	bool sealed;
	/* 初始化时重映射读回不符：START 被拒绝 */
	bool broken;
	/* 上一次停止没有复位 MCU */
	bool stop_unconfirmed;
	/* 某次恢复没能重新启动 MCU */
	bool resume_failed;
	/* BL31 初始化时 CRU_GLB_RST_ST bit8 为 1（某次全局复位由 PMU1SGRF CRC 校验触发） */
	bool crc_reset;
	/* 清除 PMU1GRF_SOC_CON7 中 MCU 的复位保持位之后，读回仍有位置位 */
	bool rst_hold;
	/*
	 * 某次系统恢复时 SYSMEM 防火墙或 MCU 的取指、SRAM 重映射不符，写回后仍
	 * 不符，或写回后相符但没能保持 MCU 复位
	 */
	bool sram_insecure;
	/* 某次 START 或系统恢复时 SYSMEM 防火墙与 BL31 初始化时的读回不符 */
	bool fw_mismatch;
	/* MCU 没有在限时内到达停止点，或没有停机 */
	uint32_t stop_timeouts;
	/* 总线接口没有在限时内空闲 */
	uint32_t idle_timeouts;
	/* 调试版：BL31 初始化之后 SRAM 区 7 的读回（msi_db_check_sram()） */
	bool sram_checked;
	bool sram_ever_changed;
	uint32_t sram_changed;		/* 最近一次发现不符（从未不符时为最近一次）读回的不符字数 */
	uint32_t sram_first;		/* 其中第一个字的地址，没有时为 0 */
	/* 调试版：BL31 初始化时对上一次启动留下的区 7 的读回 */
	bool sram_prev_checked;
	bool sram_prev_changed;
	bool sram_prev_test_changed;	/* 测试字不为 0 */
	uint32_t sram_prev_first;	/* 第一个不符的字的地址，没有时为 0 */
	uint32_t sram_prev_words;	/* 不符的字数 */
	uint32_t sram_prev_test;	/* 测试字的值 */
} msi_db;

static spinlock_t msi_db_lock;

/*
 * SYSMEM 防火墙在 BL31 初始化时的读回，按 msi_db_fw_off() 的顺序存放。
 * msi_doorbell_init() 由 plat_rockchip_pmu_init() 调用，此前
 * plat_rockchip_soc_init() 的 sgrf_init() 已按 secure.c 配置防火墙。
 */
static uint32_t msi_db_fw[MSI_DB_FW_REGS];

/*
 * msi_doorbell_init() 已完成：通用延时定时器已初始化（bl31_platform_setup()
 * 先于 plat_rockchip_pmu_init() 初始化它），MMU 已打开。
 */
static bool msi_db_initialised;

static uintptr_t msi_db_param(uint32_t off)
{
	return MSI_DB_M0_SRAM_BASE + MSI_DB_M0_PARAM_OFFSET + off;
}

static void msi_db_write_param(uint32_t off, uint32_t val)
{
	mmio_write_32(msi_db_param(off), val);
}

static uint32_t msi_db_read_param(uint32_t off)
{
	return mmio_read_32(msi_db_param(off));
}

static size_t msi_db_image_size(void)
{
	return (size_t)(rk3588_m0_doorbell_bin_end - rk3588_m0_doorbell_bin);
}

/*
 * 把 MCU 镜像复制到 SRAM。镜像中的参数区为 0（doorbell.ld），复制后魔数无
 * 效：此时被释放的 MCU 立即停机。
 */
static void msi_db_copy_image(void)
{
	size_t size = msi_db_image_size();
	uint32_t word;
	size_t i;

	for (i = 0U; i < size; i += 4U) {
		memcpy(&word, rk3588_m0_doorbell_bin + i, sizeof(word));
		mmio_write_32(MSI_DB_M0_SRAM_BASE + i, word);
	}

	dsb();
}

#if DEBUG
/*
 * 调试版：区 7 中 MCU 镜像与 MCU 栈之间的部分（空闲区）。BL31 初始化时清零，
 * 并在顶端写入清零标记；MCU 与 BL31 此后都不写空闲区。
 */
#define MSI_DB_M0_SPARE_TOP	(MSI_DB_M0_SRAM_BASE + MSI_DB_M0_SRAM_SIZE - \
				 MSI_DB_M0_STACK_SIZE)

/*
 * 清零标记：空闲区顶端的两个字。MCU 镜像在调试版与发行版中相同，发行版 BL31
 * 不清零空闲区；从发行版热复位到调试版时，区 7 中是同一镜像，空闲区却不是 0。
 * 仅凭镜像，下一次启动的 BL31 初始化会把这种情形报告为区 7 被改写。因此，上
 * 一次启动的读回仅在标记存在时进行（msi_db_check_sram_previous_boot()）。
 * 标记避开预留的测试字地址 MSI_DB_SRAM_TEST_WORD（0xFF0FF040）。
 *
 * 测试字位于空闲区，调试版 BL31 初始化时清零。上一次启动的读回单独报告测试
 * 字的值：启动阶段在更低的地址写区 7 时，第一个不符的地址不是测试字，仅凭该
 * 地址会漏掉测试字的改动。
 */
#define MSI_DB_SPARE_MARK	(MSI_DB_M0_SPARE_TOP - 8U)
#define MSI_DB_SPARE_MARK_0	0x5a42444dU	/* "MDBZ" */
#define MSI_DB_SPARE_MARK_1	(~MSI_DB_SPARE_MARK_0)
#define MSI_DB_SRAM_TEST_WORD	0xff0ff040U

CASSERT(MSI_DB_SPARE_MARK >= (MSI_DB_M0_SRAM_BASE + MSI_DB_M0_IMAGE_MAX),
	assert_msi_db_spare_mark_above_image);
CASSERT((MSI_DB_SRAM_TEST_WORD >= (MSI_DB_M0_SRAM_BASE + MSI_DB_M0_IMAGE_MAX)) &&
	((MSI_DB_SRAM_TEST_WORD + 4U) <= MSI_DB_SPARE_MARK),
	assert_msi_db_spare_mark_test_word);

/* 一次读回的结果 */
struct msi_db_sram_diff {
	uint32_t changed;	/* 不符的字数 */
	uintptr_t first;	/* 第一个不符的字的地址，没有时为 0 */
	uint32_t first_val;	/* 该字读到的值 */
};

static void msi_db_clear_spare(void)
{
	uintptr_t addr;

	for (addr = MSI_DB_M0_SRAM_BASE + msi_db_image_size();
	     addr < MSI_DB_SPARE_MARK; addr += 4U)
		mmio_write_32(addr, 0U);

	mmio_write_32(MSI_DB_SPARE_MARK, MSI_DB_SPARE_MARK_0);
	mmio_write_32(MSI_DB_SPARE_MARK + 4U, MSI_DB_SPARE_MARK_1);
	dsb();
}

/*
 * 区 7 中 addr 处应有的值：镜像区为镜像的内容，清零标记为标记，空闲区的其余
 * 部分为 0。参数区（EL3 与 MCU 都写）不比对，返回 false。
 */
static bool msi_db_sram_expect(uintptr_t addr, uint32_t *expect)
{
	size_t i = addr - MSI_DB_M0_SRAM_BASE;

	if ((i >= MSI_DB_M0_PARAM_OFFSET) &&
	    (i < (MSI_DB_M0_PARAM_OFFSET + MSI_DB_M0_PARAM_SIZE)))
		return false;

	*expect = 0U;
	if (i < msi_db_image_size())
		memcpy(expect, rk3588_m0_doorbell_bin + i, sizeof(*expect));
	else if (addr == MSI_DB_SPARE_MARK)
		*expect = MSI_DB_SPARE_MARK_0;
	else if (addr == (MSI_DB_SPARE_MARK + 4U))
		*expect = MSI_DB_SPARE_MARK_1;

	return true;
}

/* 读回区 7 中栈以下的部分，与本 BL31 写入的内容比对。 */
static void msi_db_compare_sram(struct msi_db_sram_diff *diff)
{
	uint32_t expect;
	uint32_t word;
	uintptr_t addr;

	diff->changed = 0U;
	diff->first = 0U;
	diff->first_val = 0U;

	for (addr = MSI_DB_M0_SRAM_BASE; addr < MSI_DB_M0_SPARE_TOP; addr += 4U) {
		if (!msi_db_sram_expect(addr, &expect))
			continue;

		word = mmio_read_32(addr);
		if (word != expect) {
			if (diff->changed == 0U) {
				diff->first = addr;
				diff->first_val = word;
			}
			diff->changed++;
		}
	}
}

/*
 * 调试版：检查 SRAM 区 7 仍是本 BL31 写入的内容，即 MCU 镜像（参数区除外，
 * EL3 与 MCU 都写参数区）、清零的空闲区与清零标记。MCU 与 BL31 都不再写这些
 * 字，字不符说明有其它主设备写了区 7，而 SRAM 防火墙本应阻止这种写入。这是对
 * 该前提的安全侧读回。结果经 RK_SIP_MSI_DOORBELL_STATUS 报告，并仅在
 * RK3588_MSI_DOORBELL_RUNTIME_LOG=1 时输出到串口（platform.mk）。调用方持锁。
 */
static void msi_db_check_sram(const char *when)
{
	struct msi_db_sram_diff diff;

	if (msi_db.broken)
		return;

	msi_db_compare_sram(&diff);

	/* 保留最近一次发现不符的结果，供 STATUS 报告；从未不符时记最近一次。 */
	msi_db.sram_checked = true;
	if ((diff.changed != 0U) || !msi_db.sram_ever_changed) {
		msi_db.sram_changed = diff.changed;
		msi_db.sram_first = (uint32_t)diff.first;
	}

	if (diff.changed != 0U) {
		msi_db.sram_ever_changed = true;
		ERROR("MSI doorbell: SRAM region 7 changed at %s: %u words, first 0x%lx = 0x%x, test word 0x%x = 0x%x\n",
		      when, diff.changed, (unsigned long)diff.first, diff.first_val,
		      MSI_DB_SRAM_TEST_WORD, mmio_read_32(MSI_DB_SRAM_TEST_WORD));
	} else {
		NOTICE("MSI doorbell: SRAM region 7 intact at %s\n", when);
	}
}

/*
 * 调试版：BL31 初始化时，在复制镜像之前读回上一次启动留下的区 7，覆盖上一次
 * 启动直到复位为止的写入。仅当以下两项都成立时读回：
 *  - 清零标记存在：空闲区已由调试版 BL31 初始化清零，且之后未经会重写该标记的
 *    阶段覆盖（发行版 BL31 不写空闲区）；
 *  - 区 7 中是本镜像（参数区除外）：上一次启动的镜像与本次相同。
 * 冷启动后 SRAM 的内容未知，两项通常不成立。结果记入单独的 STATUS 标志与
 * x4～x6（第一个不符的地址、不符的字数、测试字的值），不计入本次启动的读回；
 * BL31 初始化时的日志总是输出到串口。
 * 限制：bootrom、DDR 初始化或 SPL 在复位后写区 7 时，结果同样报告为改动。
 */
static void msi_db_check_sram_previous_boot(void)
{
	struct msi_db_sram_diff diff;
	size_t size = msi_db_image_size();
	uint32_t expect;
	uint32_t test;
	size_t i;

	if ((mmio_read_32(MSI_DB_SPARE_MARK) != MSI_DB_SPARE_MARK_0) ||
	    (mmio_read_32(MSI_DB_SPARE_MARK + 4U) != MSI_DB_SPARE_MARK_1)) {
		NOTICE("MSI doorbell: SRAM region 7 has no clear mark of a debug BL31, previous boot not checked\n");
		return;
	}

	for (i = 0U; i < size; i += 4U) {
		if (msi_db_sram_expect(MSI_DB_M0_SRAM_BASE + i, &expect) &&
		    (mmio_read_32(MSI_DB_M0_SRAM_BASE + i) != expect)) {
			NOTICE("MSI doorbell: SRAM region 7 holds no image of a previous boot, not checked\n");
			return;
		}
	}

	msi_db_compare_sram(&diff);
	test = mmio_read_32(MSI_DB_SRAM_TEST_WORD);
	msi_db.sram_prev_checked = true;
	msi_db.sram_prev_first = (uint32_t)diff.first;
	msi_db.sram_prev_words = diff.changed;
	msi_db.sram_prev_test = test;
	if (test != 0U)
		msi_db.sram_prev_test_changed = true;

	if (diff.changed != 0U) {
		msi_db.sram_prev_changed = true;
		ERROR("MSI doorbell: SRAM region 7 changed at previous boot: %u words, first 0x%lx = 0x%x, test word 0x%x = 0x%x\n",
		      diff.changed, (unsigned long)diff.first, diff.first_val,
		      MSI_DB_SRAM_TEST_WORD, test);
	} else {
		NOTICE("MSI doorbell: SRAM region 7 intact at previous boot\n");
	}
}
#else
static void msi_db_clear_spare(void)
{
}

static void msi_db_check_sram(const char *when)
{
	(void)when;
}

static void msi_db_check_sram_previous_boot(void)
{
}
#endif

static bool pmu_m0_reset_held(unsigned int bit)
{
	return (mmio_read_32(PMU1CRU_BASE + CRU_SOFTRST_CON(0)) &
		BIT_32(bit)) != 0U;
}

/* 仅保持 MCU 内核复位（与 TRM 复位值 0x2000 一致，不单独复位总线接口）。 */
static void pmu_m0_hold_reset(void)
{
	mmio_write_32(PMU1CRU_BASE + CRU_SOFTRST_CON(0),
		      BIT_WITH_WMSK(PMU_CM0_SRST_CORE));
	dsb();
}

/*
 * 清除 PMU1GRF_SOC_CON7 中 MCU 的复位保持位，并读回比对。任一位置位时，全局
 * 复位不复位 MCU 的内核或总线接口：MCU 可能在复位后继续运行，在下一次启动的
 * BL31 初始化之前访问门铃块与 GICD。因此，BL31 初始化时与软复位前清除这两位，
 * 写使能仅覆盖这两位。PMU1GRF 按非安全可写处理，非安全世界此后仍可重新置位。
 * 读回仍有位置位时返回 false。
 */
static bool pmu_m0_clear_rst_hold(void)
{
	uint32_t con;

	mmio_write_32(PMU1GRF_BASE + PMU1GRF_SOC_CON(7),
		      PMU1GRF_SOC_CON7_MCU_HOLD << REG_MSK_SHIFT);
	dsb();

	con = mmio_read_32(PMU1GRF_BASE + PMU1GRF_SOC_CON(7));
	if ((con & PMU1GRF_SOC_CON7_MCU_HOLD) == 0U)
		return true;

	ERROR("MSI doorbell: PMU1GRF_SOC_CON7 reads back 0x%x, PMU M0 reset hold not cleared\n",
	      con);
	return false;
}

/*
 * 打开 MCU 的时钟并恢复为已知值。非安全世界关闭时钟时，MCU 无法到达停止
 * 点，也无法完成挂起的传输；降低时钟时，停止可能超时。
 */
static void pmu_m0_set_clocks(void)
{
	uint32_t sel = mmio_read_32(PMU1CRU_BASE + CRU_CLKSEL_CON(1));

	mmio_write_32(PMU1CRU_BASE + PMU1CRU_AUTOCS_CM0_CON1,
		      WITH_16BITS_WMSK(0U));
	mmio_write_32(PMU1CRU_BASE + PMU1CRU_AUTOCS_CM0_CON0,
		      PMU1CRU_AUTOCS_CM0_CON0_RESET);
	if (((sel >> PMU_CM0_ROOT_SEL_SHIFT) & PMU_CM0_ROOT_SEL_MASK) !=
	    PMU_CM0_ROOT_SEL_400M) {
		mmio_write_32(PMU1CRU_BASE + CRU_CLKSEL_CON(1),
			      BITS_WITH_WMASK(PMU_CM0_ROOT_SEL_400M,
					      PMU_CM0_ROOT_SEL_MASK,
					      PMU_CM0_ROOT_SEL_SHIFT));
	}
	mmio_write_32(PMU1CRU_BASE + CRU_CLKGATE_CON(0),
		      PMU_CM0_CLK_GATES << REG_MSK_SHIFT);
	dsb();
}

static bool pmu_m0_state_final(uint32_t state)
{
	return (state == MSI_DB_STATE_STOPPED) ||
	       (state == MSI_DB_STATE_FAULT) ||
	       (state == MSI_DB_STATE_HALTED);
}

/*
 * 等到确认 MCU 不再执行指令：MCU 报告最终状态（STOPPED、FAULT 或 HALTED，在
 * 最后一次访问之后、进入 WFI 循环之前写入），或者 PMU1GRF_SOC_STS 显示它在
 * 睡眠、halt 或锁定。锁定的 MCU 不执行指令，也就不再发起数据访问；它是否还发
 * 出取指没有记载，按不再发起访问处理（推断）。调用方随后仍等待总线接口空闲。
 * 调用前魔数已清除，运行本镜像的 MCU 在下一轮扫描之前停机。超时返回 false。
 */
static bool pmu_m0_wait_halted(void)
{
	uint32_t us;

	for (us = 0U; ; us++) {
		if ((mmio_read_32(PMU1GRF_BASE + PMU1GRF_SOC_ST) &
		     PMU1GRF_MCU_HALTED_MSK) != 0U)
			return true;

		if (pmu_m0_state_final(msi_db_read_param(MSI_DB_PARAM_STATE_OFF))) {
			/* 状态字之后仅有 DSB 与 WFI。 */
			udelay(MSI_DB_WFI_SETTLE_US);
			return true;
		}

		if (us >= MSI_DB_HALT_TIMEOUT_US)
			return false;

		udelay(1U);
	}
}

/*
 * 等 MCU 的总线接口没有挂起的传输：在传输中途复位总线接口，互连可能一直等待
 * 应答。总线接口保持复位时没有在途的传输，且 BIU_STS 可能读 0，因此跳过等
 * 待。超时返回 false。
 */
static bool pmu_m0_wait_idle(void)
{
	uint32_t us;

	if (pmu_m0_reset_held(PMU_CM0_SRST_BIU))
		return true;

	for (us = 0U; (mmio_read_32(PMU1GRF_BASE + PMU1GRF_BIU_STS) &
		       PMU1GRF_MCU_NOPENDINGTRANS) == 0U; us++) {
		if (us >= MSI_DB_IDLE_TIMEOUT_US) {
			msi_db.idle_timeouts++;
			ERROR("MSI doorbell: PMU M0 bus not idle (%u times)\n",
			      msi_db.idle_timeouts);
			return false;
		}

		udelay(1U);
	}

	return true;
}

/*
 * 停止 MCU 并保持复位。
 *
 * handshake：MCU 以有效参数运行本镜像。先请它到达停止点：MCU 清除门铃块
 * 签名，报告 STOPPED。
 *
 * 然后清除魔数：运行本镜像的 MCU 在下一轮扫描之前停机；此后被非安全世界释放
 * 的 MCU 立即停机，不访问门铃块。
 *
 * 内核不在复位中时，仅在确认 MCU 已停在 WFI 中或已锁定（pmu_m0_wait_halted()）
 * 之后才保持复位；无论哪种情形，总线接口都须先没有挂起的传输（pmu_m0_wait_idle()）。
 * 限时内无法确认任何一项时（例如 MCU 阻塞在一次传输上，或非安全世界持续压低其
 * 时钟），不复位 MCU，以免在传输中途复位：此时 MCU 可能仍在访问门铃块，调用
 * 方须继续预留门铃块。下一次停止会再试。
 *
 * MCU 已保持复位时返回 RK_SIP_E_SUCCESS；没有复位 MCU 时返回
 * RK_SIP_E_TIMEOUT。
 */
static int msi_db_stop_mcu(bool handshake)
{
	bool core_released;
	uint32_t state = 0U;
	uint32_t us;

	pmu_m0_set_clocks();

	core_released = !pmu_m0_reset_held(PMU_CM0_SRST_CORE);
	if (handshake && core_released) {
		msi_db_write_param(MSI_DB_PARAM_STOP_OFF, MSI_DB_STOP_REQUEST);
		dsb();

		for (us = 0U; ; us++) {
			state = msi_db_read_param(MSI_DB_PARAM_STATE_OFF);
			if ((state == MSI_DB_STATE_STOPPED) ||
			    (state == MSI_DB_STATE_FAULT))
				break;

			if (us >= MSI_DB_STOP_TIMEOUT_US) {
				msi_db.stop_timeouts++;
				ERROR("MSI doorbell: PMU M0 did not stop (state 0x%x, %u times)\n",
				      state, msi_db.stop_timeouts);
				break;
			}

			udelay(1U);
		}
	}

	msi_db_write_param(MSI_DB_PARAM_MAGIC_OFF, 0U);
	dsb();

	if (core_released && !pmu_m0_wait_halted()) {
		msi_db.stop_timeouts++;
		msi_db.stop_unconfirmed = true;
		ERROR("MSI doorbell: PMU M0 did not halt (state 0x%x, PMU1GRF_SOC_STS 0x%x, %u times), left out of reset\n",
		      msi_db_read_param(MSI_DB_PARAM_STATE_OFF),
		      mmio_read_32(PMU1GRF_BASE + PMU1GRF_SOC_ST),
		      msi_db.stop_timeouts);
		return RK_SIP_E_TIMEOUT;
	}

	if (!pmu_m0_wait_idle()) {
		msi_db.stop_unconfirmed = true;
		ERROR("MSI doorbell: PMU M0 left out of reset\n");
		return RK_SIP_E_TIMEOUT;
	}

	pmu_m0_hold_reset();
	msi_db.stop_unconfirmed = false;

	msi_db_write_param(MSI_DB_PARAM_STOP_OFF, 0U);
	msi_db_write_param(MSI_DB_PARAM_STATE_OFF, 0U);
	dsb();

	return RK_SIP_E_SUCCESS;
}

/*
 * 门铃块必须是固定的 MSI_DB_BLOCK_BASE，且是非安全 DRAM：位于 FDT 报告的
 * DRAM 之内（FDT 报告时），并且不与任何已启用的 DDR 防火墙区重叠；这些区覆
 * 盖 BL31、OP-TEE 与 DDR 别名窗口。调用方给出的地址先比较、再做运算，因此
 * SMC64 调用方的 64 位值不会造成回绕。
 */
static bool msi_db_block_ok(u_register_t base)
{
	uint64_t dram_top;
	uint64_t end;
	uint64_t rgn_base;
	uint64_t rgn_top;
	uint32_t con;
	uint32_t rgn;
	unsigned int i;

	if (base != MSI_DB_BLOCK_BASE)
		return false;

	/* 不会溢出：见 MSI_DB_BLOCK_BASE 的 CASSERT。 */
	end = (uint64_t)MSI_DB_BLOCK_BASE + MSI_DB_BLOCK_SIZE;

	dram_top = rockchip_get_dram_size();
	if ((dram_top != 0U) && (end > dram_top))
		return false;

	con = mmio_read_32(FIREWALL_DDR_BASE + FIREWALL_DDR_CON);
	for (i = 0U; i < FIREWALL_DDR_RGN_CNT; i++) {
		if ((con & BIT_32(i)) == 0U)
			continue;

		/* 15 位的 MB 数：低于 32 GB，不会溢出。 */
		rgn = mmio_read_32(FIREWALL_DDR_BASE + FIREWALL_DDR_RGN(i));
		rgn_base = FW_RGN_BASE_MB(rgn) << 20;
		rgn_top = FW_RGN_TOP_MB(rgn) << 20;
		if ((MSI_DB_BLOCK_BASE < rgn_top) && (rgn_base < end))
			return false;
	}

	return true;
}

/*
 * MCU 在 SRAM 防火墙区 7 中运行，secure.c 把该区设为安全区。区 7 不是安全
 * 区时，非安全世界或 PCIe 设备能改写 MCU 的代码，而 MCU 访问总线时可能是安
 * 全主设备。因此每次装入都对照 secure.c 的配置检查区 7 的上下界与使能位，并
 * 把 SYSMEM 防火墙与 BL31 初始化时的读回比对（msi_db_fw_compare()）。
 */
static bool msi_db_sram_secure(void)
{
	uint32_t con = mmio_read_32(FIREWALL_SYSMEM_BASE + FIREWALL_SYSMEM_CON);
	uint32_t rgn = mmio_read_32(FIREWALL_SYSMEM_BASE +
				    FIREWALL_SYSMEM_RGN(MSI_DB_SRAM_RGN));
	uint32_t map = RG_MAP_SRAM_SECURE(MSI_DB_SRAM_RGN_TOP_KB,
					  MSI_DB_SRAM_RGN_BASE_KB);

	if (((con & BIT_32(MSI_DB_SRAM_RGN)) != 0U) &&
	    ((rgn & MSI_DB_SRAM_RGN_MASK) == map))
		return true;

	ERROR("MSI doorbell: SRAM firewall region %u not Secure (CON 0x%x, RGN 0x%x)\n",
	      MSI_DB_SRAM_RGN, con, rgn);
	return false;
}

/* 第 i 个保存的 SYSMEM 防火墙寄存器的偏移：先 RGN，再 MST，最后 CON。 */
static uint32_t msi_db_fw_off(unsigned int i)
{
	if (i < MSI_DB_FW_RGNS)
		return FIREWALL_SYSMEM_RGN(i);

	i -= MSI_DB_FW_RGNS;
	if (i < MSI_DB_FW_MSTS)
		return FIREWALL_SYSMEM_MST(i);

	return FIREWALL_SYSMEM_CON;
}

/*
 * 系统挂起后，上游 TF-A 仅恢复 DSU 防火墙：pmu.c 的 dsu_restore_early() 整组
 * 写回保存的 RGN、MST 与 CON。SYSMEM 防火墙在挂起中是否保持没有记载；任一区、
 * 主设备权限或使能位丢失时，非安全主设备可能改写区 7 中的 MCU 代码，仅检查区
 * 7 的上下界与使能位无法发现主设备权限的丢失。因此 BL31 初始化时保存全部
 * SYSMEM 防火墙寄存器的读回，系统恢复时逐项比对，不符时整组写回并读回核对。
 * 这些寄存器的位定义没有资料，与 dsu_restore_early() 一样按整字保存与写回。
 * 写回的是初始化时的读回：安全负载（例如 OP-TEE）此后改动的防火墙设置会被
 * 覆盖，因此 platform.mk 要求 SPD=none。
 */
static void msi_db_fw_save(void)
{
	unsigned int i;

	for (i = 0U; i < MSI_DB_FW_REGS; i++)
		msi_db_fw[i] = mmio_read_32(FIREWALL_SYSMEM_BASE + msi_db_fw_off(i));
}

/*
 * 读回 SYSMEM 防火墙，与 BL31 初始化时的读回逐项比对。返回不符的寄存器数；
 * 有不符时置 fw_mismatch（STATUS 的 MSI_DB_STATUS_FW_MISMATCH），并输出一
 * 行，含其中第一个寄存器的偏移、读回与保存的值。调用方持锁。
 */
static unsigned int msi_db_fw_compare(void)
{
	unsigned int changed = 0U;
	unsigned int first = 0U;
	uint32_t first_val = 0U;
	uint32_t val;
	unsigned int i;

	for (i = 0U; i < MSI_DB_FW_REGS; i++) {
		val = mmio_read_32(FIREWALL_SYSMEM_BASE + msi_db_fw_off(i));
		if (val != msi_db_fw[i]) {
			if (changed == 0U) {
				first = i;
				first_val = val;
			}
			changed++;
		}
	}

	if (changed != 0U) {
		msi_db.fw_mismatch = true;
		ERROR("MSI doorbell: SYSMEM firewall differs from BL31 initialisation: %u registers, first offset 0x%x = 0x%x (was 0x%x)\n",
		      changed, msi_db_fw_off(first), first_val, msi_db_fw[first]);
	}

	return changed;
}

/* 按 RGN、MST、CON 的顺序写回 BL31 初始化时的读回。 */
static void msi_db_fw_restore(void)
{
	unsigned int i;

	for (i = 0U; i < MSI_DB_FW_REGS; i++)
		mmio_write_32(FIREWALL_SYSMEM_BASE + msi_db_fw_off(i), msi_db_fw[i]);

	dsb();
}

#if DEBUG
/* secure.c 以区 0 把 SRAM 的 0～4 KB（SRAM 入口代码）设为安全区 */
#define MSI_DB_SRAM_ENTRY_TOP_KB	4U

/*
 * 调试版：secure.c 写入第 i 个保存的 SYSMEM 防火墙寄存器的值（*val）与写入
 * 覆盖的位（*mask）；secure.c 不写该寄存器时返回 false。依据 secure.c：
 *  - secure_region_init() 先以读-改-写清除 CON 的 bit1～7，再经
 *    sram_fw_rgn_config() 以整字写 RGN0（0～4 KB，值为 0）与 RGN7
 *    （960～1024 KB，值为 0x00ff00f0），并以读-改-写置 CON 的 bit0、bit7。
 *    RGN1～6 与 CON 的 bit8～31 不写。
 *  - secure_fw_master_init() 以整字写全部 MST：MST(19)、MST(38) 为
 *    0x000000ff，MST(41) 为 0，其余为 0x00ff00ff。
 */
static bool msi_db_fw_expect(unsigned int i, uint32_t *val, uint32_t *mask)
{
	*mask = 0xffffffffU;

	if (i < MSI_DB_FW_RGNS) {
		if (i == 0U) {
			*val = RG_MAP_SRAM_SECURE(MSI_DB_SRAM_ENTRY_TOP_KB, 0U);
		} else if (i == MSI_DB_SRAM_RGN) {
			*val = RG_MAP_SRAM_SECURE(MSI_DB_SRAM_RGN_TOP_KB,
						  MSI_DB_SRAM_RGN_BASE_KB);
		} else {
			return false;
		}

		return true;
	}

	i -= MSI_DB_FW_RGNS;
	if (i < MSI_DB_FW_MSTS) {
		if ((i == 19U) || (i == 38U))
			*val = 0x000000ffU;
		else if (i == 41U)
			*val = 0U;
		else
			*val = 0x00ff00ffU;

		return true;
	}

	*mask = 0xffU;
	*val = BIT_32(0) | BIT_32(MSI_DB_SRAM_RGN);
	return true;
}

/*
 * 调试版：输出 BL31 初始化时保存的 SYSMEM 防火墙读回（RGN0～7、MST0～42、CON
 * 共 52 个字，每行一个：类别、偏移与值），并与 secure.c 的写入值逐项比较。
 * 不符的寄存器以 ERROR 单独一行标出，另附 secure.c 的写入值；最后输出一行
 * 结论，不符时含不符的个数、第一个不符的偏移、读回值与 secure.c 的写入值。
 * 用途：恢复时的比对以这组读回为基准，基准本身与 secure.c 不符时（例如更早
 * 的启动阶段改动过防火墙），恢复时的比对无法发现。
 */
static void msi_db_fw_dump(void)
{
	unsigned int changed = 0U;
	unsigned int first = 0U;
	const char *kind;
	uint32_t mask;
	uint32_t val;
	unsigned int i;

	NOTICE("MSI doorbell: SYSMEM firewall at BL31 initialisation (%u registers):\n",
	       MSI_DB_FW_REGS);

	for (i = 0U; i < MSI_DB_FW_REGS; i++) {
		if (i < MSI_DB_FW_RGNS)
			kind = "RGN";
		else if (i < (MSI_DB_FW_RGNS + MSI_DB_FW_MSTS))
			kind = "MST";
		else
			kind = "CON";

		if (!msi_db_fw_expect(i, &val, &mask)) {
			NOTICE("MSI doorbell:   %s 0x%02x = 0x%08x (not written by secure.c)\n",
			       kind, msi_db_fw_off(i), msi_db_fw[i]);
		} else if ((msi_db_fw[i] & mask) == val) {
			NOTICE("MSI doorbell:   %s 0x%02x = 0x%08x\n",
			       kind, msi_db_fw_off(i), msi_db_fw[i]);
		} else {
			if (changed == 0U)
				first = i;
			changed++;
			ERROR("MSI doorbell:   %s 0x%02x = 0x%08x MISMATCH: secure.c writes 0x%08x (mask 0x%08x)\n",
			      kind, msi_db_fw_off(i), msi_db_fw[i], val, mask);
		}
	}

	if (changed == 0U) {
		NOTICE("MSI doorbell: SYSMEM firewall at BL31 initialisation matches secure.c\n");
		return;
	}

	(void)msi_db_fw_expect(first, &val, &mask);
	ERROR("MSI doorbell: SYSMEM firewall at BL31 initialisation differs from secure.c: %u registers, first offset 0x%x = 0x%x (secure.c writes 0x%x, mask 0x%x)\n",
	      changed, msi_db_fw_off(first), msi_db_fw[first], val, mask);
}
#else
static void msi_db_fw_dump(void)
{
}
#endif

/* 非安全组 1：GICD_IGROUPR 位为 1，GICD_IGRPMODR 位为 0 */
static bool msi_db_intid_is_g1ns(uint32_t intid)
{
	uintptr_t off = (uintptr_t)(intid / 32U) * 4U;
	uint32_t bit = BIT_32(intid % 32U);

	return ((mmio_read_32(PLAT_GICD_BASE + GICD_IGROUPR + off) & bit) != 0U) &&
	       ((mmio_read_32(PLAT_GICD_BASE + GICD_IGRPMODR + off) & bit) == 0U);
}

static int msi_db_intids_ok(u_register_t first, u_register_t count,
			    u_register_t mask)
{
	uint32_t typer = mmio_read_32(PLAT_GICD_BASE + GICD_TYPER);
	uint32_t max_intid = (((typer & TYPER_IT_LINES_NO_MASK) + 1U) * 32U) - 1U;
	uint32_t i;

	/* 不返回 -1：调用方无法把它与 SMC_UNK 区分。 */
	if ((typer & GICD_TYPER_MBIS) == 0U)
		return RK_SIP_E_NOT_IMPLEMENTED;

	if ((first < MIN_SPI_ID) || (first > max_intid) || (count == 0U) ||
	    (count > MSI_DB_MAX_SLOTS) || (count > (max_intid - first + 1U)))
		return RK_SIP_E_INVALID_PARAM;

	if ((mask == 0U) || ((mask >> count) != 0U))
		return RK_SIP_E_INVALID_PARAM;

	for (i = 0U; i < count; i++) {
		if (((mask & BIT_64(i)) != 0U) &&
		    !msi_db_intid_is_g1ns((uint32_t)first + i))
			return RK_SIP_E_INVALID_PARAM;
	}

	return RK_SIP_E_SUCCESS;
}

static bool msi_db_remap_ok(uint32_t code, uint32_t sram)
{
	return ((mmio_read_32(PMU1SGRF_BASE + PMU1SGRF_MCU_CODE_REMAP) & 0xffffU) == code) &&
	       ((mmio_read_32(PMU1SGRF_BASE + PMU1SGRF_MCU_SRAM_REMAP) & 0xffffU) == sram);
}

/* MCU 的取指窗口与 SRAM 窗口指向区 7 中的镜像；不是时输出两者的读回。 */
static bool msi_db_image_remap_ok(void)
{
	if (msi_db_remap_ok(MSI_DB_M0_REMAP, MSI_DB_M0_REMAP))
		return true;

	ERROR("MSI doorbell: PMU1SGRF remap reads back 0x%x 0x%x\n",
	      mmio_read_32(PMU1SGRF_BASE + PMU1SGRF_MCU_CODE_REMAP),
	      mmio_read_32(PMU1SGRF_BASE + PMU1SGRF_MCU_SRAM_REMAP));
	return false;
}

/* 把 MCU 的取指窗口与 SRAM 窗口指向区 7 中的镜像，并读回比对。 */
static bool msi_db_set_image_remap(void)
{
	mmio_write_32(PMU1SGRF_BASE + PMU1SGRF_MCU_CODE_REMAP,
		      WITH_16BITS_WMSK(MSI_DB_M0_REMAP));
	mmio_write_32(PMU1SGRF_BASE + PMU1SGRF_MCU_SRAM_REMAP,
		      WITH_16BITS_WMSK(MSI_DB_M0_REMAP));
	dsb();

	return msi_db_image_remap_ok();
}

/* 把 MCU 的可重映射外设窗口指向门铃块，并读回比对。 */
static bool msi_db_set_block_remap(void)
{
	uint32_t peri = (MSI_DB_BLOCK_BASE >> 16) & 0xffffU;

	mmio_write_32(PMU1SGRF_BASE + PMU1SGRF_MCU_PERI_REMAP,
		      WITH_16BITS_WMSK(peri));
	dsb();

	if ((mmio_read_32(PMU1SGRF_BASE + PMU1SGRF_MCU_PERI_REMAP) & 0xffffU) == peri)
		return true;

	ERROR("MSI doorbell: PMU1SGRF peripheral remap reads back 0x%x\n",
	      mmio_read_32(PMU1SGRF_BASE + PMU1SGRF_MCU_PERI_REMAP));
	return false;
}

/*
 * 装入 MCU 镜像与锁存的参数，设置地址重映射，释放 MCU。仅能在
 * msi_db_stop_mcu() 成功之后调用：本函数一开始仅保持内核复位，不单边复位
 * 总线接口。写镜像、参数与重映射期间内核复位一直保持。魔数在重映射读回之后
 * 最后写入，被非安全世界提前释放的 MCU 不会以不完整的参数或重映射运行。释放
 * 时先清除总线接口复位位（防御非安全世界预置位），再释放内核。
 */
static int msi_db_load_and_run(void)
{
	uint32_t state = 0U;
	unsigned int fw_changed;
	bool sram_ok;
	uint32_t us;

	/*
	 * 三项检查都执行：SYSMEM 防火墙的比对（不符时置 fw_mismatch，见
	 * msi_db_fw_compare()）与区 7 的检查在 BROKEN 时同样执行，不符时各输出
	 * ERROR。两者只读 SYSMEM 防火墙的寄存器，与 BROKEN 所指的 PMU1SGRF 重
	 * 映射无关，BROKEN 时读取同样安全。
	 */
	fw_changed = msi_db_fw_compare();
	sram_ok = msi_db_sram_secure();
	if (msi_db.broken || !sram_ok || (fw_changed != 0U))
		return RK_SIP_E_DEVICE_ERROR;

	pmu_m0_hold_reset();
	pmu_m0_set_clocks();

	msi_db_copy_image();

	msi_db_write_param(MSI_DB_PARAM_BLOCK_OFF, MCU_PERI_REMAP_BASE);
	msi_db_write_param(MSI_DB_PARAM_GICD_OFF, MCU_PERI_FIXED_BASE +
			   (uint32_t)(PLAT_GICD_BASE - MCU_PERI_FIXED_TARGET));
	msi_db_write_param(MSI_DB_PARAM_FIRST_INTID_OFF, msi_db.first_intid);
	msi_db_write_param(MSI_DB_PARAM_SLOT_COUNT_OFF, msi_db.slot_count);
	msi_db_write_param(MSI_DB_PARAM_MASK_LO_OFF, (uint32_t)msi_db.mask);
	msi_db_write_param(MSI_DB_PARAM_MASK_HI_OFF, (uint32_t)(msi_db.mask >> 32));
	msi_db_write_param(MSI_DB_PARAM_STOP_OFF, 0U);
	msi_db_write_param(MSI_DB_PARAM_STATE_OFF, 0U);
	dsb();

	/* 内核复位保持中：以下停止仅清除魔数。 */
	if (!msi_db_set_image_remap() || !msi_db_set_block_remap()) {
		(void)msi_db_stop_mcu(false);
		return RK_SIP_E_DEVICE_ERROR;
	}

	if ((mmio_read_32(PMU1GRF_BASE + PMU1GRF_SOC_ST) &
	     PMU1GRF_PMU1SGRF_CRC_RST_REQ) != 0U) {
		ERROR("MSI doorbell: PMU1SGRF CRC check error\n");
		(void)msi_db_stop_mcu(false);
		return RK_SIP_E_DEVICE_ERROR;
	}

	msi_db_write_param(MSI_DB_PARAM_MAGIC_OFF, MSI_DB_PARAM_MAGIC);
	dsb();

	/* 先释放总线接口，再释放内核（与 RK3399 的 M0 启动顺序相同）。 */
	mmio_write_32(PMU1CRU_BASE + CRU_SOFTRST_CON(0),
		      WMSK_BIT(PMU_CM0_SRST_BIU));
	dsb();
	udelay(MSI_DB_BIU_RELEASE_US);
	mmio_write_32(PMU1CRU_BASE + CRU_SOFTRST_CON(0),
		      WMSK_BIT(PMU_CM0_SRST_CORE));
	dsb();

	for (us = 0U; us < MSI_DB_RUN_TIMEOUT_US; us++) {
		state = msi_db_read_param(MSI_DB_PARAM_STATE_OFF);
		if (state == MSI_DB_STATE_RUNNING)
			return RK_SIP_E_SUCCESS;

		if (state == MSI_DB_STATE_FAULT)
			break;

		udelay(1U);
	}

	ERROR("MSI doorbell: PMU M0 did not start (state 0x%x, PMU1GRF_SOC_STS 0x%x)\n",
	      state, mmio_read_32(PMU1GRF_BASE + PMU1GRF_SOC_ST));
	(void)msi_db_stop_mcu(true);
	return RK_SIP_E_TIMEOUT;
}

/*
 * x1：门铃块物理地址，须为 MSI_DB_BLOCK_BASE
 * x2：槽 0 的 INTID
 * x3：槽数
 * x4：轮询的槽，bit i 对应槽 i（SMC32 调用方仅能选槽 0～31）
 *
 * 参数先于 SEAL 检查：参数合法的 START 在 SEAL 之后返回 RK_SIP_E_DENIED
 * （-5）；参数不合法时仍按参数校验返回 RK_SIP_E_INVALID_PARAM（-2）或
 * RK_SIP_E_NOT_IMPLEMENTED（-3）。第一次成功的调用锁存 x2～x4，此后的调用必
 * 须给出相同的值。MCU 运行时调用会重新启动它。先停止 MCU 失败时，调用返回
 * RK_SIP_E_TIMEOUT，MCU 保持 msi_db_stop_mcu() 留下的状态。
 *
 * 拒绝时的日志使用 NOTICE：发行版 TF-A 的日志级别为 NOTICE，WARN 在发行版中被
 * 编译去除。
 */
static int msi_doorbell_start(u_register_t block, u_register_t first,
			      u_register_t count, u_register_t mask)
{
	int ret;

	if (!msi_db_block_ok(block)) {
		NOTICE("MSI doorbell: block 0x%lx refused\n", block);
		return RK_SIP_E_INVALID_PARAM;
	}

	ret = msi_db_intids_ok(first, count, mask);
	if (ret != RK_SIP_E_SUCCESS) {
		NOTICE("MSI doorbell: INTIDs %lu+%lu (mask 0x%lx) refused\n",
		       first, count, mask);
		return ret;
	}

	spin_lock(&msi_db_lock);

	if (msi_db.sealed) {
		spin_unlock(&msi_db_lock);
		NOTICE("MSI doorbell: START refused after SEAL\n");
		return RK_SIP_E_DENIED;
	}

	if (msi_db.latched &&
	    ((first != msi_db.first_intid) || (count != msi_db.slot_count) ||
	     (mask != msi_db.mask))) {
		spin_unlock(&msi_db_lock);
		NOTICE("MSI doorbell: INTIDs %lu+%lu (mask 0x%lx) differ from the first start\n",
		       first, count, mask);
		return RK_SIP_E_DENIED;
	}

	msi_db_check_sram("START");
	ret = msi_db_stop_mcu(msi_db.running);
	msi_db.running = false;
	if (ret == RK_SIP_E_SUCCESS) {
		msi_db.first_intid = (uint32_t)first;
		msi_db.slot_count = (uint32_t)count;
		msi_db.mask = mask;

		ret = msi_db_load_and_run();
		if (ret == RK_SIP_E_SUCCESS) {
			msi_db.running = true;
			msi_db.latched = true;
		}
	}

	spin_unlock(&msi_db_lock);

	if (ret == RK_SIP_E_SUCCESS) {
		NOTICE("MSI doorbell: PMU M0 started, block 0x%x, INTIDs %lu+%lu\n",
		       MSI_DB_BLOCK_BASE, first, count);
	}

	return ret;
}

/*
 * 停止失败时 MCU 也不再算作运行：魔数已清除，它在下一轮扫描之前停机；此后
 * 的 STOP、START、挂起或复位会再次尝试保持其复位。
 */
static int msi_doorbell_stop(void)
{
	int ret;

	spin_lock(&msi_db_lock);
	ret = msi_db_stop_mcu(msi_db.running);
	msi_db.running = false;
	msi_db_check_sram("STOP");
	spin_unlock(&msi_db_lock);

	return ret;
}

/*
 * 此后 START 一律被拒绝，直到 BL31 重新初始化。SEAL 不停止 MCU：成功路径上
 * SEAL 时 MCU 正在运行，此后继续运行；此刻没有运行的 MCU 不会再被启动（系统
 * 恢复仅重新启动挂起前在运行的 MCU）。
 */
static int msi_doorbell_seal(void)
{
	bool first;
	bool running;

	spin_lock(&msi_db_lock);
	first = !msi_db.sealed;
	msi_db.sealed = true;
	running = msi_db.running;
	spin_unlock(&msi_db_lock);

	if (first) {
		NOTICE("MSI doorbell: sealed, PMU M0 %s\n",
		       running ? "running" : "stopped");
	}

	return RK_SIP_E_SUCCESS;
}

static uint32_t msi_db_sat16(uint32_t val)
{
	return (val > 0xffffU) ? 0xffffU : val;
}

/* RK_SIP_MSI_DOORBELL_STATUS，见 msi_doorbell_abi.h。SEAL 之后仍允许。 */
static uintptr_t msi_doorbell_status(void *handle)
{
	uint32_t flags = 0U;
	uint32_t timeouts;
	uint32_t first;
	uint32_t prev_first;
	uint32_t prev_words;
	uint32_t prev_test;

	spin_lock(&msi_db_lock);

	if (msi_db.running)
		flags |= MSI_DB_STATUS_RUNNING;
	if (msi_db.sealed)
		flags |= MSI_DB_STATUS_SEALED;
	if (msi_db.latched)
		flags |= MSI_DB_STATUS_LATCHED;
	if (msi_db.broken)
		flags |= MSI_DB_STATUS_BROKEN;
	if (msi_db.stop_unconfirmed)
		flags |= MSI_DB_STATUS_STOP_UNCONFIRMED;
	if (msi_db.resume_failed)
		flags |= MSI_DB_STATUS_RESUME_FAILED;
	if (msi_db.sram_checked)
		flags |= MSI_DB_STATUS_SRAM_CHECKED;
	if (msi_db.sram_ever_changed)
		flags |= MSI_DB_STATUS_SRAM_CHANGED;
	if (msi_db.crc_reset)
		flags |= MSI_DB_STATUS_CRC_RESET;
	if (msi_db.rst_hold)
		flags |= MSI_DB_STATUS_RST_HOLD;
	if (msi_db.sram_prev_checked)
		flags |= MSI_DB_STATUS_SRAM_PREV_CHECKED;
	if (msi_db.sram_prev_changed)
		flags |= MSI_DB_STATUS_SRAM_PREV_CHANGED;
	if (msi_db.sram_insecure)
		flags |= MSI_DB_STATUS_SRAM_INSECURE;
	if (msi_db.sram_prev_test_changed)
		flags |= MSI_DB_STATUS_SRAM_PREV_TEST;
	if (msi_db.fw_mismatch)
		flags |= MSI_DB_STATUS_FW_MISMATCH;

	flags |= msi_db_sat16(msi_db.sram_changed) << 16;
	timeouts = msi_db_sat16(msi_db.stop_timeouts) |
		   (msi_db_sat16(msi_db.idle_timeouts) << 16);
	first = msi_db.sram_first;
	prev_first = msi_db.sram_prev_first;
	prev_words = msi_db.sram_prev_words;
	prev_test = msi_db.sram_prev_test;

	spin_unlock(&msi_db_lock);

	SMC_RET7(handle, RK_SIP_E_SUCCESS, flags, timeouts, first, prev_first,
		 prev_words, prev_test);
}

uintptr_t msi_doorbell_sip_handler(uint32_t smc_fid,
				   u_register_t x1,
				   u_register_t x2,
				   u_register_t x3,
				   u_register_t x4,
				   void *handle)
{
	switch (smc_fid) {
	case RK_SIP_MSI_DOORBELL_START:
		SMC_RET1(handle, msi_doorbell_start(x1, x2, x3, x4));

	case RK_SIP_MSI_DOORBELL_STOP:
		SMC_RET1(handle, msi_doorbell_stop());

	case RK_SIP_MSI_DOORBELL_VERSION:
		SMC_RET1(handle, MSI_DB_SVC_VERSION);

	case RK_SIP_MSI_DOORBELL_SEAL:
		SMC_RET1(handle, msi_doorbell_seal());

	case RK_SIP_MSI_DOORBELL_STATUS:
		return msi_doorbell_status(handle);

	default:
		SMC_RET1(handle, SMC_UNK);
	}
}

/*
 * 不握手地停止 MCU 并保持复位（BL31 初始化与系统恢复时）。冷启动、全局复位
 * 或 PD_PMU1 断电之后，PMU1CRU 仅保持内核复位（TRM 复位值 0x2000），总线接口
 * 不在复位中；内核在复位中时 MCU 不执行指令，不发起新的访问。本函数仅保持内核
 * 复位，不单独复位总线接口。MCU 在运行时（被更早的启动阶段或
 * 非安全世界释放）按停止流程停止。返回值同 msi_db_stop_mcu()。
 */
static int msi_db_hold_mcu(void)
{
	if (pmu_m0_reset_held(PMU_CM0_SRST_CORE))
		pmu_m0_hold_reset();

	return msi_db_stop_mcu(false);
}

void msi_doorbell_init(void)
{
	uint32_t rst_st;

	/* 装入前与系统恢复时比对的基准，见 msi_db_fw_save()。 */
	msi_db_fw_save();

	/*
	 * soc.c 置位 PMU1GRF 自身的复位保持位（SOC_CON7 bit12）。按位名，
	 * SOC_CON7 在全局复位中保持原值，非安全世界在上一次启动中置位的 MCU
	 * 保持位在本次启动仍有效，因此初始化时也清除。
	 */
	if (!pmu_m0_clear_rst_hold())
		msi_db.rst_hold = true;

	/* 停止失败时，直到某次停止成功之前 START 都会失败。 */
	if (msi_db_hold_mcu() != RK_SIP_E_SUCCESS)
		ERROR("MSI doorbell: PMU M0 runs at BL31 initialisation and could not be stopped\n");

	/*
	 * 调试版输出保存的读回（约 54 行）。放在尝试停止 MCU（失败时先输出
	 * ERROR）之后：串口输出这些行需要时间，其间不让更早的启动阶段遗留的
	 * MCU 继续运行。
	 */
	msi_db_fw_dump();

	msi_db_check_sram_previous_boot();
	msi_db_copy_image();
	msi_db_clear_spare();
	if (!msi_db_set_image_remap())
		msi_db.broken = true;

	if ((mmio_read_32(PMU1GRF_BASE + PMU1GRF_SOC_ST) &
	     PMU1GRF_PMU1SGRF_CRC_RST_REQ) != 0U)
		NOTICE("MSI doorbell: PMU1SGRF CRC check error flag set\n");

	/*
	 * 运行时改写 con9～con12 是否会使 PMU1SGRF 的 CRC 校验出错没有记载；
	 * 出错时全局复位，表现为开发板反复重启。记下复位原因，供 STATUS 报告。
	 * 本服务不清除该位（见 CRU_GLB_RST_ST_PMUSGRF_CRC），日志输出整个寄存器
	 * 的值，供判断该位是否保留了更早的复位原因。
	 */
	rst_st = mmio_read_32(CRU_BASE + CRU_GLB_RST_ST);
	if ((rst_st & CRU_GLB_RST_ST_PMUSGRF_CRC) != 0U) {
		msi_db.crc_reset = true;
		NOTICE("MSI doorbell: CRU_GLB_RST_ST 0x%x: a global reset was triggered by the PMU1SGRF CRC check\n",
		       rst_st);
	}

	msi_db_initialised = true;
}

/*
 * PSCI SYSTEM_SUSPEND 在最后一个在线的 CPU 上执行，不会有 SiP 调用同时进
 * 行；仍然持锁。MCU 轮询 DRAM，而 DRAM 将进入自刷新：停止 MCU；先前的停止
 * 没有复位 MCU 时，再试一次。失败时挂起仍然进行，MCU 不在复位中但魔数已清
 * 除（除非阻塞在一次传输上，它在下一轮扫描之前停机），恢复时再试停止。
 */
void msi_doorbell_suspend(void)
{
	spin_lock(&msi_db_lock);
	msi_db_check_sram("suspend");
	if ((msi_db.running || msi_db.stop_unconfirmed) &&
	    (msi_db_stop_mcu(msi_db.running) != RK_SIP_E_SUCCESS))
		ERROR("MSI doorbell: PMU M0 not held in reset for suspend\n");
	spin_unlock(&msi_db_lock);
}

/*
 * 系统恢复，无论 MCU 挂起前是否在运行：
 *  1. 保持 MCU 复位。
 *  2. 比对 SYSMEM 防火墙与 BL31 初始化时的读回，以及（初始化时重映射读回正常
 *     时）MCU 的取指、SRAM 重映射，两者分别处理：防火墙不符时整组写回，重映射
 *     不符时重写重映射，各自读回核对；仅一项不符时不写另一项，两项都相符时不
 *     写任何寄存器。挂起中丢失的配置可能使非安全主设备改写区 7 中的镜像，或使
 *     被释放的 MCU 从别处取指；写回能恢复对区 7 的保护，因此无论第 1 步是否成
 *     功都写回。有一项不符、且写回后仍不符或第 1 步失败时，置 sram_insecure。
 *  3. 第 1 步成功时，无论第 2 步的结果，都重新复制参数无效的镜像（调试版另清
 *     零空闲区），不启动 MCU。SRAM 在挂起中是否掉电未确认；复制之后，被非安全
 *     世界释放的 MCU 立即停机。区 7 仍不是安全区时，非安全主设备此后仍可能改
 *     写镜像，复制不能防止这一点。第 1 步失败时不复制：MCU 可能正在执行区 7
 *     中的镜像。
 *  4. 挂起前 MCU 在运行、第 1 步成功、第 2 步两项都相符（或写回后相符）时，重
 *     新装入并启动它。否则 MCU 不再启动：直到下一次启动，门铃字不再转发，
 *     STATUS 报告 MSI_DB_STATUS_RESUME_FAILED。
 */
void msi_doorbell_resume(void)
{
	bool held;
	bool fw_ok;
	bool remap_ok;
	bool rewritten = false;

	spin_lock(&msi_db_lock);
	msi_db_check_sram("resume");

	held = (msi_db_hold_mcu() == RK_SIP_E_SUCCESS);

	fw_ok = (msi_db_fw_compare() == 0U);
	if (!fw_ok) {
		msi_db_fw_restore();
		fw_ok = (msi_db_fw_compare() == 0U);
		rewritten = true;
	}

	/*
	 * 初始化时重映射读回不符（broken）时不比对重映射，remap_ok 取真：START
	 * 与恢复都不启动 MCU，下面的输出另行区分 broken。重映射相符时不重写：
	 * 运行时改写 PMU1SGRF 是否触发 CRC 校验未确认。
	 */
	remap_ok = msi_db.broken || msi_db_image_remap_ok();
	if (!remap_ok) {
		remap_ok = msi_db_set_image_remap();
		rewritten = true;
	}

	if (rewritten) {
		if (!fw_ok || !remap_ok) {
			msi_db.sram_insecure = true;
			ERROR("MSI doorbell: SYSMEM firewall or PMU M0 remap still differs after rewriting at resume\n");
		} else if (!held && msi_db.broken) {
			/* broken 时重映射既不比对也不重写，写回的只有防火墙 */
			msi_db.sram_insecure = true;
			ERROR("MSI doorbell: SYSMEM firewall rewritten at resume, PMU M0 remap not checked (broken), PMU M0 not held in reset\n");
		} else if (!held) {
			msi_db.sram_insecure = true;
			ERROR("MSI doorbell: SYSMEM firewall and PMU M0 remap rewritten at resume, PMU M0 not held in reset\n");
		} else if (msi_db.broken) {
			NOTICE("MSI doorbell: SYSMEM firewall restored after resume, PMU M0 remap not checked (broken)\n");
		} else {
			NOTICE("MSI doorbell: SYSMEM firewall and PMU M0 remap restored after resume\n");
		}
	}

	if (held) {
		msi_db_copy_image();
		msi_db_clear_spare();
	}

	if (msi_db.running &&
	    (!held || !fw_ok || !remap_ok ||
	     (msi_db_load_and_run() != RK_SIP_E_SUCCESS))) {
		msi_db.running = false;
		msi_db.resume_failed = true;
		ERROR("MSI doorbell: PMU M0 not started again after resume\n");
	}
	spin_unlock(&msi_db_lock);
}

/*
 * PSCI SYSTEM_RESET 执行时，另一个 CPU 可能正在门铃 SiP 调用中（OS 或
 * hypervisor 不一定先停止其它 CPU），因此要持锁，但等锁有上限：随后的全局
 * 复位也会复位 MCU。为此先清除 PMU1GRF_SOC_CON7 中 MCU 的复位保持位，该步
 * 不取锁，锁一直被占用时同样执行。锁一直被占用时跳过停止；停止失败时复位仍
 * 然进行。
 *
 * panic 也经 plat_panic_handler 到达这里。panic 可能早于
 * bl31_platform_setup() 开头的 generic_delay_timer_init()，这时 udelay() 不
 * 可用；msi_doorbell_init() 完成时定时器必定已初始化。panic 发生在 MMU 打开
 * 之前（例如某个 CPU 的热启动入口）时，锁所在的内存按 Device 类型访问，而独
 * 占访问指令对 Device 内存是否有效由实现定义，spin_trylock() 可能一直失败。
 * 因此 msi_doorbell_init() 完成之前或 MMU 关闭时，仅清除复位保持位，不取锁、
 * 不延时、不停止 MCU；随后的全局复位复位 MCU。
 */
void msi_doorbell_reset(void)
{
	bool hold_cleared;
	uint32_t us;

	hold_cleared = pmu_m0_clear_rst_hold();

	if (!msi_db_initialised || ((read_sctlr_el3() & SCTLR_M_BIT) == 0U))
		return;

	for (us = 0U; !spin_trylock(&msi_db_lock); us++) {
		if (us >= MSI_DB_LOCK_TIMEOUT_US) {
			ERROR("MSI doorbell: busy, PMU M0 not stopped before reset\n");
			return;
		}

		udelay(1U);
	}

	if (!hold_cleared)
		msi_db.rst_hold = true;

	msi_db_check_sram("reset");
	if ((msi_db.running || msi_db.stop_unconfirmed) &&
	    (msi_db_stop_mcu(msi_db.running) != RK_SIP_E_SUCCESS))
		ERROR("MSI doorbell: PMU M0 not held in reset before reset\n");
	spin_unlock(&msi_db_lock);
}
