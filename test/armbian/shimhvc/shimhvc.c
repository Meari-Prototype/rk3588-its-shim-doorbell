// SPDX-License-Identifier: GPL-2.0
/*
 * shimhvc：rk3588-its-shim-doorbell 测试模块。从 EL1 发出 GIC ITS 垫片的 hypervisor 调用并打印返回值，然后拒绝保持
 * 加载（insmod 故意报错；结果在 dmesg 里）。只在垫片运行时加载（shimstat.py 在 0x08000000 找到 RKITSHIM）：没有
 * 垫片时，HVC 会交给当时占用 EL2 的程序，或者是未定义指令。panic=1 发送测试 panic 调用（垫片只在诊断模式下响应，
 * ItsShimMode 位 3）：板子复位，下一次启动跳过垫片。
 */
#include <linux/arm-smccc.h>
#include <linux/module.h>
#include <linux/slab.h>

static uint state_id = 0xC6000000;
module_param(state_id, uint, 0444);
MODULE_PARM_DESC(state_id, "function ID of the state query (default 0xC6000000)");
static bool psci;
module_param(psci, bool, 0444);
MODULE_PARM_DESC(psci, "also send two CPU_ON calls that must fail: to a core that does not exist and to an online core");
static bool test_panic;
module_param_named(panic, test_panic, bool, 0444);
MODULE_PARM_DESC(panic, "send the test panic call");
static bool smc;
module_param(smc, bool, 0444);
MODULE_PARM_DESC(smc, "also send the vendor calls through SMC (the shim answers them; TF-A would return -1), "
		 "the protect-firmware call (0x86000001, done at ExitBootServices; a second call must return 0 and change "
		 "nothing) and SDEI_VERSION (0xC4000020: the shim refuses SDEI, -1)");
static uint badentry;
module_param(badentry, uint, 0444);
MODULE_PARM_DESC(badentry, "MPIDR of a core taken offline first (e.g. 0x700 after echo 0 > .../cpu7/online): send CPU_ON "
		 "to it with entry points the shim must refuse with INVALID_ADDRESS (-9): 0, unaligned, the shim memory, "
		 "the firmware volume, TF-A");

static void call_conduit(const char *what, u32 id, bool use_smc)
{
	struct arm_smccc_res res;

	if (use_smc)
		arm_smccc_1_1_smc(id, &res);
	else
		arm_smccc_1_1_hvc(id, &res);
	pr_info("shimhvc: %s %-12s 0x%08x -> x0 0x%016lx x1 0x%016lx x2 0x%016lx x3 0x%016lx\n",
		use_smc ? "smc" : "hvc", what, id, res.a0, res.a1, res.a2, res.a3);
}

static void call(const char *what, u32 id)
{
	call_conduit(what, id, false);
}

static int __init shimhvc_init(void)
{
	call("call count", 0x8600FF00);
	call("call uid", 0x8600FF01);
	call("revision", 0x8600FF03);
	call("state", state_id);
	call("unknown", 0x8600FF7F);
	if (psci) {
		struct arm_smccc_res res;

		/* MPIDR 0x800：Aff1 = 8，RK3588 上没有这个核（0x000-0x700）。PSCI：INVALID_PARAMETERS (-2)。 */
		arm_smccc_1_1_smc(0xC4000003, 0x800, 0, 0, &res);
		pr_info("shimhvc: CPU_ON 0x800 (no such core) -> %ld\n", (long)res.a0);
		/* MPIDR 0x100：核 1，在线，入口 0：垫片先检查入口，INVALID_ADDRESS (-9)。 */
		arm_smccc_1_1_smc(0xC4000003, 0x100, 0, 0, &res);
		pr_info("shimhvc: CPU_ON 0x100 (online, entry 0) -> %ld\n", (long)res.a0);
		/*
		 * 同一个核，换成垫片接受的入口（4 字节对齐、普通 DRAM）：垫片先用 AFFINITY_INFO 向 TF-A 查询，
		 * 核在线时直接返回 ALREADY_ON (-4)，不转发 CPU_ON；垫片须释放该核的 CPU_ON 槽位（供后续热插拔测试使用）。
		 */
		{
			void *buf = kmalloc(64, GFP_KERNEL);

			if (buf) {
				arm_smccc_1_1_smc(0xC4000003, 0x100, virt_to_phys(buf), 0, &res);
				pr_info("shimhvc: CPU_ON 0x100 (online, entry 0x%llx in DRAM) -> %ld\n",
					(unsigned long long)virt_to_phys(buf), (long)res.a0);
				kfree(buf);
			}
		}
	}
	if (smc) {
		call_conduit("call count", 0x8600FF00, true);
		call_conduit("revision", 0x8600FF03, true);
		call_conduit("state", state_id, true);
		call_conduit("protect fw", 0x86000001, true);
		call_conduit("sdei version", 0xC4000020, true);
	}
	if (badentry) {
		/* 每一个都必须返回 INVALID_ADDRESS (-9)，且核不启动。 */
		static const struct { const char *what; unsigned long entry; } bad[] = {
			{ "entry 0", 0x0 },
			{ "unaligned", 0x40000002 },
			{ "shim memory", 0x08000000 },
			{ "firmware volume", 0x00300000 },
			{ "TF-A", 0x00040000 },
		};
		struct arm_smccc_res res;
		int i;

		for (i = 0; i < ARRAY_SIZE(bad); i++) {
			arm_smccc_1_1_smc(0xC4000003, badentry, bad[i].entry, 0, &res);
			pr_info("shimhvc: CPU_ON 0x%x %-15s 0x%08lx -> %ld\n", badentry, bad[i].what, bad[i].entry,
				(long)res.a0);
		}
	}
	if (test_panic) {
		pr_info("shimhvc: sending the test panic call\n");
		call("test panic", 0x86000F00);
		pr_info("shimhvc: still here: the shim refused the test panic (not in diagnostics mode?)\n");
	}
	return -ECANCELED;
}

module_init(shimhvc_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Calls the RK3588 GIC ITS shim's hypervisor services (test only)");
