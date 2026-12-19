/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MT6797 (Gemini PDA): cluster power hooks called by the arm64 PSCI CPU ops
 * (arch/arm64/kernel/psci.c), provided by drivers/soc/mediatek/
 * mt6797-cl2-power.c for the A72 cluster. Vendor 3.18 equivalent:
 * cpu_power_on_buck() / cpu_power_off_buck() in arch/arm64/kernel/psci.c.
 */
#ifndef __LINUX_SOC_MEDIATEK_MT6797_CL2_POWER_H
#define __LINUX_SOC_MEDIATEK_MT6797_CL2_POWER_H

struct psci_cluster_power_ops {
	/* before PSCI CPU_ON of @cpu; non-zero = do not boot it */
	int (*pre_cpu_on)(unsigned int cpu);
	/* after AFFINITY_INFO reported @cpu off */
	void (*post_cpu_kill)(unsigned int cpu);
};

#ifdef CONFIG_ARM64
void psci_set_cluster_power_ops(const struct psci_cluster_power_ops *ops);
#else
static inline void psci_set_cluster_power_ops(const struct psci_cluster_power_ops *ops) { }
#endif

#endif
