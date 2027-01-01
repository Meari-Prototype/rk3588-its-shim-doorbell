/*
 * Copyright (c) 2026, Meari
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * 镜像在 MCU 地址 0 运行（PMU1SGRF 取指重映射 -> 安全 SYSTEM_SRAM）。栈在同
 * 一 64 KB 的顶端，经 MCU 的 SRAM 窗口 0x20000000 访问（PMU1SGRF SRAM 重映
 * 射，目标相同）。MCU 仅用几十字节的栈；BL31 调试版检查区 7 时不检查最后
 * 1 KB（msi_doorbell.c 中的 MSI_DB_M0_STACK_SIZE）。
 */

OUTPUT_FORMAT("elf32-littlearm")
OUTPUT_ARCH(arm)
ENTRY(doorbell_main)

__stack_top = 0x20010000;

MEMORY {
	IMAGE (rx) : ORIGIN = 0x00000000, LENGTH = 0x1000
}

SECTIONS {
	.image : {
		KEEP(*(.vectors))
		ASSERT(. == 0x40, "the vector table must have 16 entries");
		/* MSI_DB_M0_PARAM_OFFSET、MSI_DB_M0_PARAM_SIZE：由 EL3 写入 */
		doorbell_params = .;
		. += 0x30;
		*(.text*)
		*(.rodata*)
		__data_start = .;
		*(.data*)
		*(.bss*)
		*(COMMON)
		__data_end = .;
		. = ALIGN(4);
	} > IMAGE

	/DISCARD/ : {
		*(.comment)
		*(.note*)
		*(.ARM.attributes)
		*(.ARM.exidx*)
	}
}

ASSERT(__data_end == __data_start, "the image must not have data or bss");
/* MSI_DB_M0_IMAGE_MAX；BL31 嵌入时 m0_fw.S 再检查一次二进制 */
ASSERT(SIZEOF(.image) <= 0x1000, "the image must fit in 4 KB");
ASSERT(SIZEOF(.image) % 4 == 0, "EL3 copies the image in words");
