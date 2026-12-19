// SPDX-License-Identifier: GPL-2.0-only
/*
 *
 * Copyright (C) 2013 ARM Limited
 *
 * Author: Will Deacon <will.deacon@arm.com>
 */

#define pr_fmt(fmt) "psci: " fmt

#include <linux/init.h>
#include <linux/of.h>
#include <linux/smp.h>
#include <linux/delay.h>
#include <linux/psci.h>
#include <linux/mm.h>
#include <linux/soc/mediatek/mt6797-cl2-power.h>

#include <uapi/linux/psci.h>

#include <asm/cpu_ops.h>
#include <asm/errno.h>
#include <asm/smp_plat.h>

static int __init cpu_psci_cpu_init(unsigned int cpu)
{
	return 0;
}

static int __init cpu_psci_cpu_prepare(unsigned int cpu)
{
	if (!psci_ops.cpu_on) {
		pr_err("no cpu_on method, not booting CPU%d\n", cpu);
		return -ENODEV;
	}

	return 0;
}

/*
 * Gemini PDA (MT6797): cluster power hooks around CPU_ON / CPU_OFF, at the
 * place where the vendor 3.18 psci.c has them (cpu_psci_cpu_boot() ->
 * cpu_power_on_buck() before CPU_ON of the first A72; cpu_psci_cpu_kill()
 * -> cpu_kill_pll_buck_ctrl() -> cpu_power_off_buck() once AFFINITY_INFO
 * reports the last A72 off). ATF's CPU_ON does not power the A72 cluster's
 * external buck and SRAM LDO, so without this a CPU_ON after both A72s were
 * off hangs. Provider: drivers/soc/mediatek/mt6797-cl2-power.c. Both run in
 * process context with the CPU hotplug lock held.
 */
static const struct psci_cluster_power_ops *cluster_power_ops;

void psci_set_cluster_power_ops(const struct psci_cluster_power_ops *ops)
{
	WRITE_ONCE(cluster_power_ops, ops);
}
EXPORT_SYMBOL_GPL(psci_set_cluster_power_ops);

static int cpu_psci_cpu_boot(unsigned int cpu)
{
	phys_addr_t pa_secondary_entry = __pa_symbol(secondary_entry);
	const struct psci_cluster_power_ops *cops = READ_ONCE(cluster_power_ops);
	int err;

	if (cops && cops->pre_cpu_on) {
		err = cops->pre_cpu_on(cpu);
		if (err) {
			pr_err("CPU%d: cluster power-on failed (%d), not booting it\n",
			       cpu, err);
			return err;
		}
	}

	/* cl2dbg (bring-up debug, 2026-09-04): marker around the CPU_ON SMC
	 * to bracket A72-cluster (cpu8/9) freezes — netconsole capture. */
	pr_info("cl2dbg: CPU_ON(%d) mpidr=0x%llx entry=0x%llx ...\n",
		cpu, cpu_logical_map(cpu), (u64)pa_secondary_entry);
	err = psci_ops.cpu_on(cpu_logical_map(cpu), pa_secondary_entry);
	pr_info("cl2dbg: CPU_ON(%d) returned %d\n", cpu, err);
	if (err)
		pr_err("failed to boot CPU%d (%d)\n", cpu, err);

	return err;
}

#ifdef CONFIG_HOTPLUG_CPU
static bool cpu_psci_cpu_can_disable(unsigned int cpu)
{
	return !psci_tos_resident_on(cpu);
}

static int cpu_psci_cpu_disable(unsigned int cpu)
{
	/* Fail early if we don't have CPU_OFF support */
	if (!psci_ops.cpu_off)
		return -EOPNOTSUPP;

	/* Trusted OS will deny CPU_OFF */
	if (psci_tos_resident_on(cpu))
		return -EPERM;

	return 0;
}

static void cpu_psci_cpu_die(unsigned int cpu)
{
	/*
	 * There are no known implementations of PSCI actually using the
	 * power state field, pass a sensible default for now.
	 */
	u32 state = PSCI_POWER_STATE_TYPE_POWER_DOWN <<
		    PSCI_0_2_POWER_STATE_TYPE_SHIFT;

	psci_ops.cpu_off(state);
}

static int cpu_psci_cpu_kill(unsigned int cpu)
{
	int err;
	unsigned long start, end;

	if (!psci_ops.affinity_info)
		return 0;
	/*
	 * cpu_kill could race with cpu_die and we can
	 * potentially end up declaring this cpu undead
	 * while it is dying. So, try again a few times.
	 */

	start = jiffies;
	end = start + msecs_to_jiffies(100);
	do {
		err = psci_ops.affinity_info(cpu_logical_map(cpu), 0);
		if (err == PSCI_0_2_AFFINITY_LEVEL_OFF) {
			const struct psci_cluster_power_ops *cops =
				READ_ONCE(cluster_power_ops);

			pr_info("CPU%d killed (polled %d ms)\n", cpu,
				jiffies_to_msecs(jiffies - start));
			if (cops && cops->post_cpu_kill)
				cops->post_cpu_kill(cpu);
			return 0;
		}

		usleep_range(100, 1000);
	} while (time_before(jiffies, end));

	pr_warn("CPU%d may not have shut down cleanly (AFFINITY_INFO reports %d)\n",
			cpu, err);
	return -ETIMEDOUT;
}
#endif

const struct cpu_operations cpu_psci_ops = {
	.name		= "psci",
	.cpu_init	= cpu_psci_cpu_init,
	.cpu_prepare	= cpu_psci_cpu_prepare,
	.cpu_boot	= cpu_psci_cpu_boot,
#ifdef CONFIG_HOTPLUG_CPU
	.cpu_can_disable = cpu_psci_cpu_can_disable,
	.cpu_disable	= cpu_psci_cpu_disable,
	.cpu_die	= cpu_psci_cpu_die,
	.cpu_kill	= cpu_psci_cpu_kill,
#endif
};

