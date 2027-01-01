#
# Copyright (c) 2026, Meari
#
# SPDX-License-Identifier: BSD-3-Clause
#

# RK3588 PMU Cortex-M0 的 MSI 门铃固件。RK3588_MSI_DOORBELL=1 时由 RK3588 的
# platform.mk 编译，BUILD 为 BL31 的编译目录；也可单独编译：
# make BUILD=<目录>。

Q			?=	@
M0_CROSS_COMPILE	?=	arm-none-eabi-
M0_CC			:=	$(M0_CROSS_COMPILE)gcc
M0_OBJCOPY		:=	$(M0_CROSS_COMPILE)objcopy

BUILD			?=	build
M0_NAME			:=	rk3588m0_doorbell
M0_ELF			:=	$(BUILD)/$(M0_NAME).elf
M0_BIN			:=	$(BUILD)/$(M0_NAME).bin

M0_CFLAGS		:=	-mcpu=cortex-m0 -mthumb -mfloat-abi=soft	\
				-std=gnu11 -Os -g -ffreestanding -nostdlib	\
				-fno-common -ffunction-sections -fdata-sections	\
				-fomit-frame-pointer -Wall -Wextra -Werror
M0_LDFLAGS		:=	-Wl,--gc-sections -Wl,--build-id=none		\
				-Wl,--fatal-warnings				\
				-Wl,-T,doorbell.ld -Wl,-Map,$(BUILD)/$(M0_NAME).map

.PHONY: all clean
.DEFAULT_GOAL := all

all: $(M0_BIN)

$(M0_ELF): doorbell.c doorbell.ld ../msi_doorbell_abi.h | $(BUILD)
	@echo "  CC      $@"
	$(Q)$(M0_CC) $(M0_CFLAGS) $(M0_LDFLAGS) -o $@ doorbell.c

$(M0_BIN): $(M0_ELF)
	@echo "  BIN     $@"
	$(Q)$(M0_OBJCOPY) -O binary $< $@

$(BUILD):
	$(Q)mkdir -p $@

clean:
	rm -f $(M0_ELF) $(M0_BIN) $(BUILD)/$(M0_NAME).map
