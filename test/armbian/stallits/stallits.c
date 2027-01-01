// SPDX-License-Identifier: GPL-2.0
/*
 * stallits：测试模块。故意让 ITS0 停住，用于在常规模式（非诊断模式）下测试 GIC ITS 垫片的看门狗：它往
 * GITS_CWRITER 处的在用命令队列里放一条命令号未定义（0xFF）的命令，并把 GITS_CWRITER 移过它。ITS 报告命令错误
 * 并停在这条命令上（GITS_CREADR 停在那里，Stalled = 1），之后的命令都不再执行：Linux 的下一条 ITS 命令 1 秒后超时。
 * ITS 使能且有待处理命令时，一旦 GITS_CREADR 10 秒没有前进，垫片就在下一次读 GITS_CREADR 时 panic（原因 11）
 * 并复位板子；下一次启动不带垫片运行并报告这次 panic。
 *
 * 破坏性：ITS0（PCIe 段 2-4）上的所有 MSI 在复位前都会停止。只为这项测试加载，只在垫片运行时加载（下面的访问
 * 经过垫片的模拟），且此时没有别的东西在发 ITS 命令。
 * 拒绝保持加载（insmod 故意报错）。
 */
#include <linux/io.h>
#include <linux/module.h>
#include <linux/sizes.h>

#define ITS0_BASE     0xFE640000UL
#define GITS_CTLR     0x00
#define GITS_CBASER   0x80
#define GITS_CWRITER  0x88
#define GITS_CREADR   0x90

static int __init stallits_init(void)
{
	void __iomem *its;
	u64 cbaser, cwriter, creadr, base, size;
	u64 *cmd;

	its = ioremap(ITS0_BASE, SZ_4K);
	if (!its)
		return -ENOMEM;
	cbaser = readq_relaxed(its + GITS_CBASER);
	cwriter = readq_relaxed(its + GITS_CWRITER) & GENMASK_ULL(19, 5);
	creadr = readq_relaxed(its + GITS_CREADR);
	base = cbaser & GENMASK_ULL(51, 12);
	size = ((cbaser & 0xFF) + 1) * SZ_4K;
	pr_info("stallits: GITS_CTLR 0x%x CBASER 0x%llx (queue 0x%llx, %llu bytes) CWRITER 0x%llx CREADR 0x%llx\n",
		readl_relaxed(its + GITS_CTLR), cbaser, base, size, cwriter, creadr);
	if (!(cbaser >> 63) || cwriter >= size || (creadr & GENMASK_ULL(19, 5)) != cwriter || (creadr & 1)) {
		pr_err("stallits: queue not valid, not idle or already stalled; nothing done\n");
		iounmap(its);
		return -EBUSY;
	}
	cmd = memremap(base + cwriter, 32, MEMREMAP_WB);
	if (!cmd) {
		iounmap(its);
		return -ENOMEM;
	}
	cmd[0] = 0xFF;            /* DW0 [7:0]：命令号，未定义 */
	cmd[1] = 0;
	cmd[2] = 0;
	cmd[3] = 0;
	memunmap(cmd);
	wmb();                    /* 垫片看到写 GITS_CWRITER 时会把命令清到 DRAM */
	writeq_relaxed((cwriter + 32) % size, its + GITS_CWRITER);
	creadr = readq_relaxed(its + GITS_CREADR);
	pr_info("stallits: GITS_CWRITER 0x%llx written, GITS_CREADR now 0x%llx (Stalled=%llu)\n",
		(cwriter + 32) % size, creadr, creadr & 1);
	iounmap(its);
	return -ECANCELED;
}

module_init(stallits_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Stalls ITS0 with an undefined command to test the RK3588 GIC ITS shim's watchdog (test only)");
