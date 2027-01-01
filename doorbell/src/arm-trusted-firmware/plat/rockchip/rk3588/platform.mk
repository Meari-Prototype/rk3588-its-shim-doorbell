#
# Copyright (c) 2024, Rockchip, Inc. All rights reserved.
#
# SPDX-License-Identifier: BSD-3-Clause
#

SOC			:=	rk3588
RK_PLAT			:=	plat/rockchip
RK_PLAT_SOC		:=	${RK_PLAT}/${SOC}
RK_PLAT_COMMON		:=	${RK_PLAT}/common

DISABLE_BIN_GENERATION	:=	1
include lib/libfdt/libfdt.mk
include lib/xlat_tables_v2/xlat_tables.mk

# GIC-600 configuration
GICV3_IMPL		:=	GIC600
GICV3_SUPPORT_GIC600   	:=      1

# Include GICv3 driver files
include drivers/arm/gic/v3/gicv3.mk

PLAT_INCLUDES		+=	-Iinclude/plat/common				\
				-Idrivers/arm/gic/v3/				\
				-Idrivers/scmi-msg/				\
				-I${RK_PLAT_COMMON}/				\
				-I${RK_PLAT_COMMON}/drivers/pmu/		\
				-I${RK_PLAT_COMMON}/drivers/parameter/		\
				-I${RK_PLAT_COMMON}/include/			\
				-I${RK_PLAT_COMMON}/pmusram/			\
				-I${RK_PLAT_COMMON}/scmi/			\
				-I${RK_PLAT_SOC}/				\
				-I${RK_PLAT_SOC}/drivers/pmu/			\
				-I${RK_PLAT_SOC}/drivers/scmi/			\
				-I${RK_PLAT_SOC}/drivers/secure/		\
				-I${RK_PLAT_SOC}/drivers/soc/			\
				-I${RK_PLAT_SOC}/include/

RK_GIC_SOURCES		:=	${GICV3_SOURCES}				\
				plat/common/plat_gicv3.c			\
				${RK_PLAT}/common/rockchip_gicv3.c

PLAT_BL_COMMON_SOURCES	:=	${XLAT_TABLES_LIB_SRCS}				\
				common/desc_image_load.c			\
				plat/common/aarch64/crash_console_helpers.S	\
				lib/bl_aux_params/bl_aux_params.c		\
				plat/common/plat_psci_common.c

ifneq (${ENABLE_STACK_PROTECTOR},0)
PLAT_BL_COMMON_SOURCES	+=	${RK_PLAT_COMMON}/rockchip_stack_protector.c
endif

BL31_SOURCES		+=	${RK_GIC_SOURCES}				\
				drivers/ti/uart/aarch64/16550_console.S		\
				drivers/delay_timer/delay_timer.c		\
				drivers/delay_timer/generic_delay_timer.c	\
				drivers/scmi-msg/base.c				\
				drivers/scmi-msg/clock.c			\
				drivers/scmi-msg/entry.c			\
				drivers/scmi-msg/reset_domain.c			\
				drivers/scmi-msg/smt.c				\
				lib/cpus/aarch64/cortex_a55.S			\
				lib/cpus/aarch64/cortex_a76.S			\
				${RK_PLAT_COMMON}/aarch64/plat_helpers.S	\
				${RK_PLAT_COMMON}/aarch64/platform_common.c	\
				${RK_PLAT_COMMON}/bl31_plat_setup.c		\
				${RK_PLAT_COMMON}/plat_pm.c			\
				${RK_PLAT_COMMON}/plat_pm_helpers.c		\
				${RK_PLAT_COMMON}/plat_topology.c		\
				${RK_PLAT_COMMON}/params_setup.c                \
				${RK_PLAT_COMMON}/pmusram/cpus_on_fixed_addr.S	\
				${RK_PLAT_COMMON}/rockchip_sip_svc.c		\
				${RK_PLAT_COMMON}/scmi/scmi.c			\
				${RK_PLAT_COMMON}/scmi/scmi_clock.c		\
				${RK_PLAT_COMMON}/scmi/scmi_rstd.c		\
				${RK_PLAT_SOC}/plat_sip_calls.c         	\
				${RK_PLAT_SOC}/plat_sip_sdmmc.c         	\
				${RK_PLAT_SOC}/rk3588_trng.c			\
				${RK_PLAT_SOC}/drivers/secure/secure.c		\
				${RK_PLAT_SOC}/drivers/soc/soc.c		\
				${RK_PLAT_SOC}/drivers/pmu/pmu.c		\
				${RK_PLAT_SOC}/drivers/pmu/pm_pd_regs.c		\
				${RK_PLAT_SOC}/drivers/scmi/rk3588_clk.c	\
				${RK_PLAT_SOC}/drivers/scmi/rk3588_rstd.c

CTX_INCLUDE_AARCH32_REGS :=     0
MULTI_CONSOLE_API	:=	1
ERRATA_A55_1530923	:=	1
WORKAROUND_CVE_2025_10263 :=	1

# System coherency is managed in hardware
HW_ASSISTED_COHERENCY	:=	1

# When building for systems with hardware-assisted coherency, there's no need to
# use USE_COHERENT_MEM. Require that USE_COHERENT_MEM must be set to 0 too.
USE_COHERENT_MEM	:=	0

ENABLE_SPE_FOR_LOWER_ELS	:= 0

PLAT_EXTRA_LD_SCRIPT	:=	1
TRNG_SUPPORT		:=	1
$(eval $(call add_define,PLAT_RK_CPU_RESET_EARLY))

# 由 PMU Cortex-M0 转发的 MSI 门铃，缺省关闭。开启时以 arm-none-eabi-gcc
# （或 ${M0_CROSS_COMPILE}gcc）从源码编译 MCU 固件；关闭时无需该工具链。
RK3588_MSI_DOORBELL	?=	0
$(eval $(call assert_boolean,RK3588_MSI_DOORBELL))
$(eval $(call add_define,RK3588_MSI_DOORBELL))

# 运行时串口，缺省关闭，仅与 RK3588_MSI_DOORBELL=1 同用。开启时
# common/bl31_plat_setup.c 在运行时保留串口，SiP 调用、挂起、恢复与复位中的
# 门铃日志才会输出。该串口与非安全世界共用，两边的输出会交错。
RK3588_MSI_DOORBELL_RUNTIME_LOG	?=	0
$(eval $(call assert_boolean,RK3588_MSI_DOORBELL_RUNTIME_LOG))

PLAT_INCLUDES		+=	-I${RK_PLAT_SOC}/drivers/msi_doorbell/

ifeq (${RK3588_MSI_DOORBELL_RUNTIME_LOG},1)
ifneq (${RK3588_MSI_DOORBELL},1)
$(error RK3588_MSI_DOORBELL_RUNTIME_LOG=1 needs RK3588_MSI_DOORBELL=1)
endif
endif

ifeq (${RK3588_MSI_DOORBELL},1)
# 系统恢复时，本服务把 SYSMEM 防火墙整组写回 BL31 初始化时的读回，安全负载
# （例如 OP-TEE）此后对防火墙的设置会被覆盖。因此仅支持不带安全负载的编译。
ifneq (${SPD},none)
$(error RK3588_MSI_DOORBELL=1 needs SPD=none (found SPD=${SPD}): at resume the MSI doorbell service rewrites the SYSMEM firewall saved at BL31 initialisation, which would undo changes made later by a secure payload)
endif
ifeq ($(shell command -v $(or ${M0_CROSS_COMPILE},arm-none-eabi-)gcc),)
$(error RK3588_MSI_DOORBELL=1 needs $(or ${M0_CROSS_COMPILE},arm-none-eabi-)gcc (an Armv6-M toolchain, see M0_CROSS_COMPILE))
endif

BUILD_M0		:=	${BUILD_PLAT}/m0
RK3588M0FW		:=	${BUILD_M0}/rk3588m0_doorbell.bin
$(eval $(call add_define_val,RK3588M0FW,\"$(RK3588M0FW)\"))

BL31_SOURCES		+=	${RK_PLAT_SOC}/drivers/msi_doorbell/msi_doorbell.c	\
				${RK_PLAT_SOC}/drivers/msi_doorbell/m0_fw.S

ifeq (${RK3588_MSI_DOORBELL_RUNTIME_LOG},1)
PLAT_RK_RUNTIME_CONSOLE	:=	1
$(eval $(call add_define,PLAT_RK_RUNTIME_CONSOLE))
endif

# ccache 不跟踪 .incbin 的文件，因此需要 CCACHE_EXTRAFILES
export CCACHE_EXTRAFILES
${BUILD_PLAT}/bl31/m0_fw.o: CCACHE_EXTRAFILES=$(RK3588M0FW)
${BUILD_PLAT}/bl31/m0_fw.o: $(RK3588M0FW)

.PHONY: $(RK3588M0FW)
$(RK3588M0FW): | $$(@D)/
	$(MAKE) -C ${RK_PLAT_SOC}/drivers/msi_doorbell/m0 BUILD=$(abspath ${BUILD_M0})
endif
