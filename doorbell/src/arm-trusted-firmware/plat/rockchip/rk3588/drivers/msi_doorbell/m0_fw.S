/*
 * Copyright (c) 2026, Meari
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/* PMU Cortex-M0 的 MSI 门铃固件，由 m0/ 编译（platform.mk） */

/*
 * 编译期检查镜像。msi_doorbell.c 按字把镜像复制到 SRAM 区 7，EL3 写其参数
 * 区，因此镜像不超过 MSI_DB_M0_IMAGE_MAX 字节，大小是 4 的整数倍，且不短于
 * MSI_DB_M0_PARAM_OFFSET + MSI_DB_M0_PARAM_SIZE（见 msi_doorbell_abi.h；
 * 汇编器不接受其中的 U 后缀，msi_doorbell.c 断言两处取值一致）。
 */
#define M0_IMAGE_MAX		0x1000
#define M0_PARAM_END		0x70

	.section .rodata.rk3588_m0_doorbell, "a"
	.balign	4
	.global	rk3588_m0_doorbell_bin
	.type	rk3588_m0_doorbell_bin, %object
rk3588_m0_doorbell_bin:
	.incbin	RK3588M0FW
	.size	rk3588_m0_doorbell_bin, . - rk3588_m0_doorbell_bin
	.global	rk3588_m0_doorbell_bin_end
rk3588_m0_doorbell_bin_end:

	.if	(rk3588_m0_doorbell_bin_end - rk3588_m0_doorbell_bin) > M0_IMAGE_MAX
	.error	"PMU M0 image larger than MSI_DB_M0_IMAGE_MAX"
	.endif
	.if	(rk3588_m0_doorbell_bin_end - rk3588_m0_doorbell_bin) % 4
	.error	"PMU M0 image size not a multiple of 4"
	.endif
	.if	(rk3588_m0_doorbell_bin_end - rk3588_m0_doorbell_bin) < M0_PARAM_END
	.error	"PMU M0 image shorter than its parameter area"
	.endif
