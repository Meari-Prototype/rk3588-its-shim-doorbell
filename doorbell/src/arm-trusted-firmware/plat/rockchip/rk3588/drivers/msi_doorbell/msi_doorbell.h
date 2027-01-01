/*
 * Copyright (c) 2026, Meari
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef MSI_DOORBELL_H
#define MSI_DOORBELL_H

#include <stdint.h>

#if RK3588_MSI_DOORBELL

uintptr_t msi_doorbell_sip_handler(uint32_t smc_fid,
				   u_register_t x1,
				   u_register_t x2,
				   u_register_t x3,
				   u_register_t x4,
				   void *handle);

/*
 * 启动时：保存 SYSMEM 防火墙的读回（secure.c 已完成配置），清除
 * PMU1GRF_SOC_CON7 中 MCU 的复位保持位，保持 MCU 复位（调试版随后输出保存的
 * 读回并与 secure.c 的写入值比较），把参数无效的镜像复制到 SRAM，并把 MCU 的
 * 取指窗口与 SRAM 窗口指向它。SYSTEM_SRAM 与 PMU1SGRF 可能在热复位后保留原
 * 内容，重映射寄存器的复位值也没有记载；不这样做时，非安全世界释放 MCU 复位
 * 可能运行上一次启动的镜像，或从未知地址取指。这样做之后，被释放的 MCU 立即
 * 停机（停在 WFI 循环中，不访问门铃块与 GICD）。调试版先读回上一次启动留下
 * 的区 7，再把区 7 中 MCU 栈以下的其余部分清零并写入清零标记，此后在 START、
 * STOP、挂起、恢复与复位时检查区 7。
 */
void msi_doorbell_init(void);
/* 系统挂起前停止 MCU，保留配置。 */
void msi_doorbell_suspend(void);
/*
 * 保持 MCU 复位，把 SYSMEM 防火墙与 MCU 的取指、SRAM 重映射同 BL31 初始化时
 * 的读回比对，防火墙不符时整组写回、重映射不符时重写重映射；MCU 保持复位时，
 * 无论比对结果，都重新复制参数无效的镜像。两项都相符（或写回后相符）、MCU
 * 保持复位且 msi_doorbell_suspend() 之前 MCU 在运行时，重新启动它。
 */
void msi_doorbell_resume(void);
/*
 * 系统复位与 panic 前清除 MCU 的复位保持位；msi_doorbell_init() 已完成、MMU
 * 已打开且本服务不忙时，另外停止 MCU。
 */
void msi_doorbell_reset(void);

#else

static inline void msi_doorbell_init(void)
{
}

static inline void msi_doorbell_suspend(void)
{
}

static inline void msi_doorbell_resume(void)
{
}

static inline void msi_doorbell_reset(void)
{
}

#endif /* RK3588_MSI_DOORBELL */

#endif /* MSI_DOORBELL_H */
