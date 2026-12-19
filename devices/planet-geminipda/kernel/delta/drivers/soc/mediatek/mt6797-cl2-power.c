// SPDX-License-Identifier: GPL-2.0
/*
 * mt6797-cl2-power.c — power the MT6797 A72 cluster (cluster 2, cpu8/cpu9)
 * on and off around CPU hotplug, the vendor way. Gemini PDA (2026-10-06,
 * hotplug/suspend rework 2026-12-14, docs/geminipda-a72.md).
 *
 * On MT6797 the A72 cluster runs from an EXTERNAL buck (DA9214 BUCKB =
 * VPROC2) plus an A72 SRAM LDO set through ATF, and ATF's PSCI CPU_ON
 * powers neither. When the last A72 goes off, ATF tears the cluster down
 * (EXT_BUCK_ISO 0x10006290 bit1 set, 0x10006218 bit0 cleared), so the next
 * CPU_ON needs the whole power-on sequence again. The vendor 3.18 kernel
 * does that in arch/arm64/kernel/psci.c for EVERY first-A72 CPU_ON and
 * last-A72 kill (cpu hotplug, HPS, and system suspend alike):
 *
 *   cpu_psci_cpu_boot(): if no A72 online: cpu_power_on_buck(cpu, 1)
 *     1. SPM 0x10006218 |= bit0
 *     2. dummy read 0x102224a0 (MCUCFG2: A72 iDVFS PLL CON0)
 *     3. assert TOPRGU SWSYSRST bit 11 (PWRAP_SPI_CTL_RST)  -> "pwrap-spi"
 *     4. DA9214 BUCKB on (page 0, reg 0x5E bit0), 1 ms      -> "vproc"
 *     5. SPM 0x10006290 &= ~3 (EXT_BUCK_ISO clear)
 *     6. deassert the reset
 *     7. 240 us, A72 SRAM LDO 1.1 V (SMC 0xC20003BF), 240 us
 *   then CPU_ON.
 *   cpu_psci_cpu_kill(): AFFINITY_INFO == OFF and no A72 left:
 *     cpu_power_off_buck(): DA9214 BUCKB off; BigiDVFSSRAMLDODisable()
 *     (a no-op in the vendor tree).
 *
 * Here the same two steps hang off the arm64 PSCI CPU ops
 * (psci_set_cluster_power_ops(), delta arch/arm64/kernel/psci.c), so every
 * A72 online — boot (this probe), sysfs, power profile, resume — goes
 * through the vendor sequence. Before this, the sequence ran once at probe
 * and an A72 CPU_ON after both A72s had been off hung (the old
 * "CPU_ON(8) hangs after SPM sleep"; userspace kept cpu8/9 offline after
 * the first suspend for that reason).
 *
 * System suspend: the vendor lets freeze/thaw_secondary_cpus() take the
 * A72s down/up and its own I2C driver talks to the DA9214 even there.
 * Mainline's I2C adapters are suspended by then (suspend_noirq), and
 * cpufreq would retune the cluster through I2C on the way up. So the A72s
 * are taken offline at PM_SUSPEND_PREPARE (tasks still running, I2C up,
 * rail goes off as on any last-A72 kill) and brought back at
 * PM_POST_SUSPEND (full power-on sequence, then cpufreq). If an A72 is
 * still online at freeze time anyway, the hooks skip the I2C steps
 * (vendor cpu_power_on_buck(cpu, 0): rail left on, only SPM/latch/LDO).
 *
 * The SPM / MCUCFG2 words are mapped without claiming the regions (they
 * belong to scpsys / mcucfg); only these two SPM bits are touched.
 *
 * vsram_b: this node is also the A72 SRAM LDO regulator (sram-supply of
 * cpu8/9), so mediatek-cpufreq can track it with VPROC2 like VSRAM_L
 * (vendor set_cur_volt_sram_b() -> BigiDVFSSRAMLDOSet(), same +100 mV /
 * <= 300 mV rule). LDO grid = vendor vosel 3..15: 900..1200 mV, 25 mV.
 * The value is written only while the cluster is powered (vendor: the LDO
 * is only touched around CPU_ON or with an A72 online); reads return the
 * last value written (vendor BigiDVFSSRAMLDOGet() returns its stored value
 * with the cluster down). At power-on the LDO is set to VPROC2 + 100 mV
 * (= the vendor's fixed 1.1 V at the LK/boot VPROC2 of 1.0 V).
 *
 * Module parameters (kernel command line: mt6797_cl2_power.<name>=):
 *   rail_off=1        vendor cpu_power_off_buck() on the last A72 kill;
 *                     0 keeps VPROC2 on (the pre-2026-12 behaviour)
 *   suspend_offline=1 take the A72s down/up around system suspend
 *
 * DT:
 *   vsram_b: cl2-power {
 *       compatible = "mediatek,mt6797-cl2-power";
 *       reg = <0 0x10006000 0 0x1000>, <0 0x10222000 0 0x1000>;
 *       reg-names = "spm", "mcucfg2";
 *       vproc-supply = <&vproc2>;
 *       resets = <&watchdog 11>;
 *       reset-names = "pwrap-spi";
 *       cpus = <&cpu8>, <&cpu9>;
 *       regulator-name = "vsram_b";
 *       regulator-min-microvolt = <1000000>;
 *       regulator-max-microvolt = <1200000>;
 *   };
 */

#include <linux/arm-smccc.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>
#include <linux/reset.h>
#include <linux/soc/mediatek/mt6797-cl2-power.h>
#include <linux/suspend.h>

#define SPM_CL2_218		0x218
#define SPM_EXT_BUCK_ISO	0x290
#define MCUCFG2_IDVFS_PLL_CON0	0x4a0
#define MTK_SIP_IDVFS_SRAMLDO_SET 0xC20003BFUL
#define CL2_MAX_CPUS		2

/* A72 SRAM LDO: vendor vosel 3..15 = 900..1200 mV in 25 mV steps */
#define SRAM_MIN_UV		900000
#define SRAM_STEP_UV		25000
#define SRAM_MIN_SEL		3
#define SRAM_N_SEL		16
#define SRAM_TRACK_UV		100000	/* vendor NORMAL_DIFF_VRSAM_VPROC */
#define SRAM_LO_UV		1000000	/* vendor MIN_VSRAM_VOLT */
#define SRAM_HI_UV		1200000	/* vendor MAX_VSRAM_VOLT */
#define SRAM_BOOT_UV		1100000	/* vendor cpu_power_on_buck() value */

static bool rail_off = true;
module_param(rail_off, bool, 0644);
MODULE_PARM_DESC(rail_off, "VPROC2 off when the last A72 goes off (vendor cpu_power_off_buck; default 1)");

static bool suspend_offline = true;
module_param(suspend_offline, bool, 0644);
MODULE_PARM_DESC(suspend_offline, "take the A72s offline at PM_SUSPEND_PREPARE and back at PM_POST_SUSPEND (default 1)");

struct cl2_power {
	struct device *dev;
	void __iomem *spm;
	void __iomem *mcucfg2;
	struct regulator *vproc;
	struct reset_control *pwrap_spi;
	int cpus[CL2_MAX_CPUS];
	int ncpus;
	struct cpumask cpumask;		/* cpu8/9 */
	bool powered;			/* power-on sequence done, not torn down since */
	bool rail_on;			/* we hold an enable on VPROC2 */
	bool in_suspend;		/* PM_SUSPEND_PREPARE .. PM_POST_SUSPEND */
	unsigned int sram_sel;		/* last A72 SRAM LDO selector written */
	struct cpumask suspended;	/* A72s we took down for system suspend */
	struct notifier_block pm_nb_pre;
	struct notifier_block pm_nb_post;
};

static struct cl2_power *cl2_inst;

static void __iomem *cl2_map(struct platform_device *pdev, const char *name)
{
	struct resource *res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);

	if (!res)
		return IOMEM_ERR_PTR(-EINVAL);
	/* shared with scpsys / mcucfg: map, don't request */
	return devm_ioremap(&pdev->dev, res->start, resource_size(res)) ?:
	       IOMEM_ERR_PTR(-ENOMEM);
}

static unsigned int sram_uv_to_sel(int uv)
{
	uv = clamp(uv, SRAM_LO_UV, SRAM_HI_UV);
	return SRAM_MIN_SEL + DIV_ROUND_UP(uv - SRAM_MIN_UV, SRAM_STEP_UV);
}

static int sram_sel_to_uv(unsigned int sel)
{
	return SRAM_MIN_UV + (sel - SRAM_MIN_SEL) * SRAM_STEP_UV;
}

static int cl2_sram_smc(struct cl2_power *cl2, unsigned int sel)
{
	struct arm_smccc_res smc;

	/* argument = mV x 100 */
	arm_smccc_smc(MTK_SIP_IDVFS_SRAMLDO_SET, sram_sel_to_uv(sel) / 10,
		      0, 0, 0, 0, 0, 0, &smc);
	if (smc.a0) {
		dev_err(cl2->dev, "A72 SRAM LDO %d uV: SMC returned 0x%lx\n",
			sram_sel_to_uv(sel), smc.a0);
		return -EIO;
	}
	cl2->sram_sel = sel;
	return 0;
}

/* vendor cpu_power_on_buck(cpu, hotplug = rail is off) */
static int cl2_power_on(struct cl2_power *cl2)
{
	unsigned long flags;
	unsigned int sel = cl2->sram_sel;
	bool enable = !cl2->rail_on;
	s64 t0, t_latch, t_unlatch;
	int ret = 0, ret2, uv;

	if (enable && cl2->in_suspend) {
		/* I2C is (or is about to be) suspended: cannot switch the rail on */
		dev_err(cl2->dev, "VPROC2 is off and system suspend is in progress\n");
		return -EBUSY;
	}

	/* SRAM LDO target: VPROC2 + 100 mV (1.1 V at the boot VPROC2 of 1.0 V) */
	if (!cl2->in_suspend) {
		uv = regulator_get_voltage(cl2->vproc);
		sel = sram_uv_to_sel(uv > 0 ? uv + SRAM_TRACK_UV : SRAM_BOOT_UV);
	}

	t0 = ktime_to_us(ktime_get());

	local_irq_save(flags);
	writel(readl(cl2->spm + SPM_CL2_218) | BIT(0), cl2->spm + SPM_CL2_218);
	(void)readl(cl2->mcucfg2 + MCUCFG2_IDVFS_PLL_CON0);
	local_irq_restore(flags);

	ret = reset_control_assert(cl2->pwrap_spi);
	if (ret) {
		dev_err(cl2->dev, "pwrap-spi reset assert failed: %d\n", ret);
		return ret;
	}
	t_latch = ktime_to_us(ktime_get());

	if (enable) {
		ret = regulator_enable(cl2->vproc);
		if (!ret)
			cl2->rail_on = true;
		udelay(1000);
	}

	local_irq_save(flags);
	writel(readl(cl2->spm + SPM_EXT_BUCK_ISO) & ~0x3u, cl2->spm + SPM_EXT_BUCK_ISO);
	local_irq_restore(flags);

	ret2 = reset_control_deassert(cl2->pwrap_spi);
	t_unlatch = ktime_to_us(ktime_get());

	dev_info(cl2->dev, "VPROC2 %s, latch window %lld us\n",
		 !enable ? "already on" : ret ? "enable FAILED" : "on", t_unlatch - t_latch);
	if (ret)
		return ret;
	if (ret2) {
		dev_err(cl2->dev, "pwrap-spi reset deassert failed: %d\n", ret2);
		return ret2;
	}

	udelay(240);
	ret = cl2_sram_smc(cl2, sel);
	udelay(240);
	if (ret)
		return ret;

	cl2->powered = true;
	dev_info(cl2->dev, "cluster powered in %lld us (SRAM LDO %d uV, SPM218=0x%08x SPM290=0x%08x)\n",
		 ktime_to_us(ktime_get()) - t0, sram_sel_to_uv(sel),
		 readl(cl2->spm + SPM_CL2_218), readl(cl2->spm + SPM_EXT_BUCK_ISO));
	return 0;
}

/* vendor cpu_power_off_buck(), after ATF tore the cluster down */
static void cl2_power_off(struct cl2_power *cl2)
{
	u32 iso = readl(cl2->spm + SPM_EXT_BUCK_ISO);
	u32 con = readl(cl2->spm + SPM_CL2_218);
	bool down = (iso & BIT(1)) && !(con & BIT(0));
	int ret;

	/* the next CPU_ON runs the whole power-on sequence again, as the vendor's */
	cl2->powered = false;

	if (!rail_off || !cl2->rail_on || cl2->in_suspend) {
		dev_info(cl2->dev, "last A72 off: cluster %s, VPROC2 left on%s\n",
			 down ? "isolated" : "NOT isolated",
			 cl2->in_suspend ? " (system suspend)" : "");
		return;
	}
	if (!down) {
		dev_warn(cl2->dev, "last A72 off but cluster not isolated (SPM218=0x%08x SPM290=0x%08x): VPROC2 left on\n",
			 con, iso);
		return;
	}
	ret = regulator_disable(cl2->vproc);
	if (!ret)
		cl2->rail_on = false;
	dev_info(cl2->dev, "last A72 off: VPROC2 off (%d)\n", ret);
}

static int cl2_pre_cpu_on(unsigned int cpu)
{
	struct cl2_power *cl2 = READ_ONCE(cl2_inst);

	if (!cl2 || !cpumask_test_cpu(cpu, &cl2->cpumask) || cl2->powered)
		return 0;
	return cl2_power_on(cl2);
}

static void cl2_post_cpu_kill(unsigned int cpu)
{
	struct cl2_power *cl2 = READ_ONCE(cl2_inst);

	if (!cl2 || !cpumask_test_cpu(cpu, &cl2->cpumask))
		return;
	if (cpumask_intersects(&cl2->cpumask, cpu_online_mask))
		return;		/* the other A72 is still up */
	cl2_power_off(cl2);
}

static const struct psci_cluster_power_ops cl2_psci_ops = {
	.pre_cpu_on = cl2_pre_cpu_on,
	.post_cpu_kill = cl2_post_cpu_kill,
};

/* ---- system suspend ------------------------------------------------------ */

/*
 * Two notifiers: kernel/cpu.c disables CPU hotplug at PM_SUSPEND_PREPARE and
 * re-enables it at PM_POST_SUSPEND from a priority-0 notifier, and a chain
 * runs in the same order for both events. So the A72s go down from a
 * notifier that runs before it and come back from one that runs after it.
 */
static void cl2_resume_cpus(struct cl2_power *cl2, bool quiet_busy)
{
	int cpu, ret;

	cl2->in_suspend = false;
	for_each_cpu(cpu, &cl2->suspended) {
		s64 t = ktime_to_us(ktime_get());

		ret = add_cpu(cpu);
		if (ret == -EBUSY && quiet_busy)
			return;		/* CPU hotplug still disabled: cl2_pm_post does it */
		dev_info(cl2->dev, "resume: cpu%d online: %d (%lld us)\n", cpu, ret,
			 ktime_to_us(ktime_get()) - t);
		if (ret)
			break;
		cpumask_clear_cpu(cpu, &cl2->suspended);
	}
	cpumask_clear(&cl2->suspended);
}

static int cl2_pm_pre(struct notifier_block *nb, unsigned long action, void *data)
{
	struct cl2_power *cl2 = container_of(nb, struct cl2_power, pm_nb_pre);
	int i, ret;

	/*
	 * PM_POST_SUSPEND reaches this notifier first in a normal resume (CPU
	 * hotplug still disabled -> add_cpu() says -EBUSY, cl2_pm_post does
	 * the work), but it is the only one called when a later notifier
	 * failed PM_SUSPEND_PREPARE (rollback, hotplug already re-enabled).
	 */
	if (action == PM_POST_SUSPEND) {
		cl2_resume_cpus(cl2, true);
		return NOTIFY_OK;
	}
	if (action != PM_SUSPEND_PREPARE)
		return NOTIFY_DONE;

	cpumask_clear(&cl2->suspended);
	if (suspend_offline) {
		for (i = cl2->ncpus - 1; i >= 0; i--) {
			int cpu = cl2->cpus[i];

			if (!cpu_online(cpu))
				continue;
			ret = remove_cpu(cpu);
			if (ret)
				dev_warn(cl2->dev, "suspend: cpu%d offline failed: %d\n", cpu, ret);
			else
				cpumask_set_cpu(cpu, &cl2->suspended);
		}
		if (cpumask_weight(&cl2->suspended))
			dev_info(cl2->dev, "suspend: cpus %*pbl offline\n",
				 cpumask_pr_args(&cl2->suspended));
	}
	/* from here on the hooks must not use I2C */
	cl2->in_suspend = true;
	return NOTIFY_OK;
}

static int cl2_pm_post(struct notifier_block *nb, unsigned long action, void *data)
{
	struct cl2_power *cl2 = container_of(nb, struct cl2_power, pm_nb_post);

	if (action != PM_POST_SUSPEND)
		return NOTIFY_DONE;
	cl2_resume_cpus(cl2, false);
	return NOTIFY_OK;
}

/* ---- vsram_b regulator ---------------------------------------------------- */

static int cl2_sram_get_voltage_sel(struct regulator_dev *rdev)
{
	struct cl2_power *cl2 = rdev_get_drvdata(rdev);

	return cl2->sram_sel;
}

static int cl2_sram_set_voltage_sel(struct regulator_dev *rdev, unsigned int sel)
{
	struct cl2_power *cl2 = rdev_get_drvdata(rdev);

	if (sel < SRAM_MIN_SEL || sel >= SRAM_N_SEL)
		return -EINVAL;
	/* cluster down: remember it; the power-on sequence sets its own value */
	if (!READ_ONCE(cl2->powered)) {
		cl2->sram_sel = sel;
		return 0;
	}
	return cl2_sram_smc(cl2, sel);
}

static const struct regulator_ops cl2_sram_ops = {
	.list_voltage = regulator_list_voltage_linear,
	.map_voltage = regulator_map_voltage_linear,
	.get_voltage_sel = cl2_sram_get_voltage_sel,
	.set_voltage_sel = cl2_sram_set_voltage_sel,
	.set_voltage_time_sel = regulator_set_voltage_time_sel,
};

static const struct regulator_desc cl2_sram_desc = {
	.name = "vsram_b",
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &cl2_sram_ops,
	.n_voltages = SRAM_N_SEL,
	.min_uV = SRAM_MIN_UV,
	.uV_step = SRAM_STEP_UV,
	.linear_min_sel = SRAM_MIN_SEL,
	.ramp_delay = 12500,	/* as VSRAM_L (vendor CPULDO settle): 8 us per 100 mV */
};

static int cl2_power_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regulator_config cfg = { };
	struct regulator_dev *rdev;
	struct cl2_power *cl2;
	int i, ret;

	cl2 = devm_kzalloc(dev, sizeof(*cl2), GFP_KERNEL);
	if (!cl2)
		return -ENOMEM;
	cl2->dev = dev;
	cl2->sram_sel = sram_uv_to_sel(SRAM_BOOT_UV);

	cl2->spm = cl2_map(pdev, "spm");
	if (IS_ERR(cl2->spm))
		return dev_err_probe(dev, PTR_ERR(cl2->spm), "spm\n");
	cl2->mcucfg2 = cl2_map(pdev, "mcucfg2");
	if (IS_ERR(cl2->mcucfg2))
		return dev_err_probe(dev, PTR_ERR(cl2->mcucfg2), "mcucfg2\n");

	cl2->vproc = devm_regulator_get(dev, "vproc");
	if (IS_ERR(cl2->vproc))
		return dev_err_probe(dev, PTR_ERR(cl2->vproc), "vproc supply\n");

	cl2->pwrap_spi = devm_reset_control_get_exclusive(dev, "pwrap-spi");
	if (IS_ERR(cl2->pwrap_spi))
		return dev_err_probe(dev, PTR_ERR(cl2->pwrap_spi), "pwrap-spi reset\n");

	for (i = 0; i < CL2_MAX_CPUS; i++) {
		struct device_node *np = of_parse_phandle(dev->of_node, "cpus", i);
		int cpu;

		if (!np)
			break;
		cpu = of_cpu_node_to_id(np);
		of_node_put(np);
		if (cpu < 0)
			return dev_err_probe(dev, cpu, "cpus[%d]\n", i);
		cl2->cpus[cl2->ncpus++] = cpu;
		cpumask_set_cpu(cpu, &cl2->cpumask);
	}
	if (!cl2->ncpus)
		return dev_err_probe(dev, -EINVAL, "no cpus\n");

	cfg.dev = dev;
	cfg.of_node = dev->of_node;
	cfg.driver_data = cl2;
	cfg.init_data = of_get_regulator_init_data(dev, dev->of_node, &cl2_sram_desc);
	rdev = devm_regulator_register(dev, &cl2_sram_desc, &cfg);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev), "vsram_b regulator\n");

	if (cpumask_intersects(&cl2->cpumask, cpu_online_mask)) {
		/* someone else powered it (not expected with maxcpus=8) */
		dev_warn(dev, "an A72 is already online - assuming the cluster is powered\n");
		cl2->powered = true;
	}

	platform_set_drvdata(pdev, cl2);
	WRITE_ONCE(cl2_inst, cl2);
	psci_set_cluster_power_ops(&cl2_psci_ops);

	cl2->pm_nb_pre.notifier_call = cl2_pm_pre;
	cl2->pm_nb_pre.priority = 1;		/* before cpu_hotplug_pm_callback */
	cl2->pm_nb_post.notifier_call = cl2_pm_post;
	cl2->pm_nb_post.priority = -1;		/* after it */
	register_pm_notifier(&cl2->pm_nb_pre);
	register_pm_notifier(&cl2->pm_nb_post);

	/* first power-on happens in the CPU_ON hook of the first add_cpu() */
	for (i = 0; i < cl2->ncpus; i++) {
		s64 t = ktime_to_us(ktime_get());

		if (cpu_online(cl2->cpus[i]))
			continue;
		ret = add_cpu(cl2->cpus[i]);
		dev_info(dev, "cpu%d online: %d (%lld us)\n", cl2->cpus[i], ret,
			 ktime_to_us(ktime_get()) - t);
		if (ret)
			break;
	}
	return 0;
}

static const struct of_device_id cl2_power_of_match[] = {
	{ .compatible = "mediatek,mt6797-cl2-power" },
	{ }
};
MODULE_DEVICE_TABLE(of, cl2_power_of_match);

static struct platform_driver cl2_power_driver = {
	.probe = cl2_power_probe,
	.driver = {
		.name = "mt6797-cl2-power",
		.of_match_table = cl2_power_of_match,
		.suppress_bind_attrs = true,	/* never unbind: owns the A72 power hooks */
	},
};
module_platform_driver(cl2_power_driver);

MODULE_DESCRIPTION("MT6797 A72 cluster power (vendor CPU_ON/kill buck sequence, Gemini PDA)");
MODULE_LICENSE("GPL");
