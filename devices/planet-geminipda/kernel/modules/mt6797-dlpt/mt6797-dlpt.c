// SPDX-License-Identifier: GPL-2.0
/*
 * MT6797 (Gemini PDA) battery brown-out protection.
 *
 * The vendor 3.18 kernel never lets the CPUs draw more than the battery
 * can deliver. It does this with four CPU power limits. PPM then turns
 * the smallest of them into per-cluster frequency and core limits. This
 * module ports that behaviour with the vendor's own numbers. The limits
 * are applied as cpufreq freq_qos maximums (the same mechanism as cpufreq
 * cooling, so the lowest of thermal and battery wins).
 *
 * 1. DLPT (drivers/misc/mediatek/power/mt6797/pmic.c dlpt_notify_handler,
 *    base/power/pbm_v1/mt_pbm.c): every 10 s,
 *      Imix = I_avg + (V_avg - 3100 mV) / R_ac           (discharging)
 *      Imix = (OCV - 3100 mV) / R_ac * 9 / 10            (charger present)
 *    capped at IMAX_MAX_VALUE 7000 mA. The budget is Imix x VBAT in mW. It
 *    is shared between CPU and GPU in proportion to what each uses now,
 *    with a CPU floor of MINIMUM_CPU_POWER 500 mW (mtk_cooler_atm.c).
 * 2. Low-battery protect (pmic.c, POWER_INT0/1/2_VOLT 3400/3250/3100 mV):
 *    below 3250 mV (level 1) or 3100 mV (level 2) the CPUs get
 *    PWRTHRO_LOW_BAT_LV1/LV2_MW = 600 mW. The limit is released above
 *    3400 mV.
 * 3. Battery over-current (POWER_BAT_OC_CURRENT_H 5950 mA): 600 mW
 *    (PWRTHRO_BAT_OC_MW).
 * 4. Battery percent (BAT_PERCENT_LINIT 15 %, no charger): 600 mW
 *    (PWRTHRO_BAT_PER_MW).
 *
 * Budget to limits: the vendor SB power table (cpu_tlp_power_tbl_SB), as
 * in PPM. Pick the configuration with the highest perf index whose power
 * index fits the budget, and cap each cluster at that configuration's OPP.
 *
 * Differences from the vendor:
 * - The vendor reads VBAT and IBAT together through the PMIC PTIM. Here
 *   they come from the mt6351-battery power supply (mt6351-gauge).
 * - R_ac is estimated as (OCV - V) / I while discharging and averaged
 *   like the vendor's ptim_rac_val_avg: at most one sample per second,
 *   none for 30 s after the charger state changes (the gauge's OCV lags
 *   that transition), and never below rac_min_mohm. Until enough samples
 *   exist it starts from a conservative default. The vendor measures
 *   R_ac precisely with the PTIM pulse, so it has no such guards.
 * - The PMIC LBAT comparator raises a hardware IRQ. Here VBAT is polled
 *   every poll_ms.
 * - PPM also takes cores offline. This module caps frequency only: a
 *   configuration with 0 cores in a cluster caps that cluster at its
 *   lowest OPP. The GPU is not limited, only accounted for.
 */
#define pr_fmt(fmt) "mt6797-dlpt: " fmt

#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/devfreq.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/pm_qos.h>
#include <linux/power_supply.h>
#include <linux/workqueue.h>

struct dlpt_pwr_row {
	int index;
	struct {
		int opp;
		int cores;
	} cl[3];
	unsigned int perf;
	unsigned int power;
};

struct dlpt_ref_row {
	unsigned int core_dynamic[16];
	unsigned int core_total[16];
	unsigned int l2[16];
};

#include "mt6797-dlpt-tables.h"

/* vendor constants (mt_pmic.h, mt_ppm_platform.h, pmic.c, mtk_cooler_atm.c) */
#define POWER_INT0_VOLT		3400
#define POWER_INT1_VOLT		3250
#define POWER_INT2_VOLT		3100
#define IMAX_MAX_VALUE		7000
#define POWER_BAT_OC_CURRENT_H	5950
#define BAT_PERCENT_LINIT	15
#define PWRTHRO_MW		600
#define MINIMUM_CPU_POWER	500
#define POWER_UVLO_VOLT_LEVEL	2600	/* mt_pmic.h */

/* MT6351 CHR_CON17: RG_UVLO_VTHL = bits 4:0, 2500 mV + 50 mV per step */
#define MT6351_CHR_CON17	0x0f9a
#define UVLO_VTHL_MASK		0x1f

/* MT6797 GPU (Mali-T880) power by frequency, stock gpufreq_power_dump */
static const struct { unsigned long khz; unsigned int mw; } gpu_pwr[] = {
	{ 900000, 1731 }, { 780000, 1372 }, { 610000, 906 }, { 520000, 714 },
	{ 442500, 556 }, { 365000, 435 }, { 238000, 239 },
};

static const unsigned int cluster_first_cpu[3] = { 0, 4, 8 };
static const char * const cluster_name[3] = { "LL", "L", "B" };

static bool enforce = true;
module_param(enforce, bool, 0644);
MODULE_PARM_DESC(enforce, "apply the caps (0 = compute and report only)");

static unsigned int poll_ms = 200;
module_param(poll_ms, uint, 0644);
MODULE_PARM_DESC(poll_ms, "VBAT poll interval for the low-battery levels (ms)");

static unsigned int dlpt_period_s = 10;
module_param(dlpt_period_s, uint, 0644);
MODULE_PARM_DESC(dlpt_period_s, "DLPT budget update interval (vendor: 10 s)");

static unsigned int rac_default_mohm = 350;
module_param(rac_default_mohm, uint, 0644);
MODULE_PARM_DESC(rac_default_mohm, "battery resistance used until measured");

/* test hook: raise level-1 threshold to provoke the 600 mW limit */
static unsigned int lbat_lv1_mv = POWER_INT1_VOLT;
module_param(lbat_lv1_mv, uint, 0644);
MODULE_PARM_DESC(lbat_lv1_mv, "low-battery level 1 threshold (vendor 3250 mV)");

/*
 * PMIC under-voltage lock-out: the PMIC cuts the power when VBAT dips
 * below it. The vendor DLPT init (pmic.c dlpt_notify_init) sets it to
 * POWER_UVLO_VOLT_LEVEL; this unit boots with 2700 mV, so a short dip under load (the
 * 200 ms VBAT poll missed it) powered the unit off during boot.
 */
static unsigned int uvlo_mv = POWER_UVLO_VOLT_LEVEL;
module_param(uvlo_mv, uint, 0444);
MODULE_PARM_DESC(uvlo_mv, "PMIC UVLO threshold set at load, 2500..2900 mV (vendor 2600; 0 = leave it)");

static unsigned int rac_min_mohm = 200;
module_param(rac_min_mohm, uint, 0644);
MODULE_PARM_DESC(rac_min_mohm, "lower bound for the measured battery resistance");

#define RAC_SAMPLES	16
#define RAC_SETTLE_S	30

static struct {
	struct mutex lock;
	struct delayed_work work;
	struct power_supply *bat, *chg;
	struct freq_qos_request req[3];
	bool req_added[3];
	unsigned long next_dlpt;	/* jiffies */

	/* last readings */
	int vbat_mv, ibat_ma, ocv_mv, soc;
	bool charger;

	/* R_ac running average */
	int rac[RAC_SAMPLES];
	int rac_n, rac_pos, rac_avg;
	unsigned long rac_next;		/* jiffies: earliest next sample */
	bool charger_seen, last_charger;

	/* protection state */
	int lbat_level;		/* 0, 1, 2 */
	bool oc, low_percent;
	int imix_ma, dlpt_mw, cpu_mw, gpu_mw, tocpu_mw, budget_mw;
	int row;
	unsigned int cap_khz[3];
	unsigned long updates;
} st;

static int ps_get(struct power_supply *ps, enum power_supply_property p,
		  int *val)
{
	union power_supply_propval v;
	int ret;

	if (!ps)
		return -ENODEV;
	ret = power_supply_get_property(ps, p, &v);
	if (!ret)
		*val = v.intval;
	return ret;
}

static void read_battery(void)
{
	int v;

	if (!st.bat)
		st.bat = power_supply_get_by_name("mt6351-battery");
	if (!st.chg)
		st.chg = power_supply_get_by_name("bq25890-charger-0");

	if (!ps_get(st.bat, POWER_SUPPLY_PROP_VOLTAGE_NOW, &v))
		st.vbat_mv = v / 1000;
	/* power-supply convention: positive = charging */
	if (!ps_get(st.bat, POWER_SUPPLY_PROP_CURRENT_NOW, &v))
		st.ibat_ma = v / 1000;
	if (!ps_get(st.bat, POWER_SUPPLY_PROP_VOLTAGE_OCV, &v))
		st.ocv_mv = v / 1000;
	if (!ps_get(st.bat, POWER_SUPPLY_PROP_CAPACITY, &v))
		st.soc = v;
	if (!ps_get(st.chg, POWER_SUPPLY_PROP_ONLINE, &v))
		st.charger = v;
}

static void rac_sample(void)
{
	int i, sum = 0, draw = -st.ibat_ma, r;

	/* the gauge's OCV lags a charger plug/unplug: wait it out */
	if (!st.charger_seen || st.charger != st.last_charger) {
		st.charger_seen = true;
		st.last_charger = st.charger;
		st.rac_next = jiffies + RAC_SETTLE_S * HZ;
		return;
	}
	/* only with a real load, while not charging, once per second */
	if (st.charger || draw < 300 || st.ocv_mv <= st.vbat_mv ||
	    time_before(jiffies, st.rac_next))
		return;
	st.rac_next = jiffies + HZ;
	r = (st.ocv_mv - st.vbat_mv) * 1000 / draw;	/* mOhm */
	if (r < 50 || r > 1500)
		return;
	st.rac[st.rac_pos] = r;
	st.rac_pos = (st.rac_pos + 1) % RAC_SAMPLES;
	if (st.rac_n < RAC_SAMPLES)
		st.rac_n++;
	for (i = 0; i < st.rac_n; i++)
		sum += st.rac[i];
	st.rac_avg = sum / st.rac_n;
}

static int rac_mohm(void)
{
	/* until a few samples exist, never trust a lower value than default */
	if (st.rac_n < 4)
		return max_t(int, st.rac_avg, rac_default_mohm);
	return max_t(int, st.rac_avg, rac_min_mohm);
}

/* vendor OPP index (0 = fastest) for a frequency: the slowest OPP >= f */
static int opp_idx(int cl, unsigned int khz)
{
	int i;

	for (i = 15; i >= 0; i--)
		if (dlpt_freq_khz[cl][i] >= khz)
			return i;
	return 0;
}

/* what the CPUs use now, from the vendor table (ppm_calc_total_power) */
static int cpu_power_now(void)
{
	int cl, total = 0;

	for (cl = 0; cl < 3; cl++) {
		unsigned int cpu, online = 0, khz = 0;
		int idx;

		for (cpu = cluster_first_cpu[cl];
		     cpu < cluster_first_cpu[cl] + (cl == 2 ? 2 : 4); cpu++) {
			if (!cpu_online(cpu))
				continue;
			online++;
			khz = max(khz, cpufreq_quick_get(cpu));
		}
		if (!online || !khz)
			continue;
		idx = opp_idx(cl, khz);
		total += dlpt_ref_tbl[cl].core_total[idx] * online +
			 dlpt_ref_tbl[cl].l2[idx];
	}
	return total;
}

static int gpu_power_now(void)
{
	struct device_node *np;
	struct devfreq *df;
	unsigned long khz;
	int i;

	np = of_find_compatible_node(NULL, NULL, "arm,mali-t880");
	if (!np)
		return 0;
	df = devfreq_get_devfreq_by_node(np);
	of_node_put(np);
	if (IS_ERR_OR_NULL(df))
		return 0;
	khz = df->previous_freq / 1000;
	for (i = 0; i < ARRAY_SIZE(gpu_pwr); i++)
		if (khz >= gpu_pwr[i].khz)
			return gpu_pwr[i].mw;
	return gpu_pwr[ARRAY_SIZE(gpu_pwr) - 1].mw;
}

/* pmic.c get_dlpt_imix() / get_dlpt_imix_charging(), pbm ma_to_mw() */
static void dlpt_update(void)
{
	int r = rac_mohm(), imix, dlpt;

	if (st.charger)
		imix = (st.ocv_mv - POWER_INT2_VOLT) * 1000 / r * 9 / 10;
	else
		imix = -st.ibat_ma + (st.vbat_mv - POWER_INT2_VOLT) * 1000 / r;
	imix = clamp(imix, 1, IMAX_MAX_VALUE);
	st.imix_ma = imix;

	dlpt = imix * st.vbat_mv / 1000;
	st.dlpt_mw = dlpt;

	/* pbm_allocate_budget_manager(): no MD / flash / leakage terms here */
	st.cpu_mw = cpu_power_now();
	st.gpu_mw = gpu_power_now();
	if (!st.gpu_mw || !st.cpu_mw)
		st.tocpu_mw = dlpt;
	else
		st.tocpu_mw = dlpt * st.cpu_mw / (st.cpu_mw + st.gpu_mw);
	if (st.tocpu_mw < MINIMUM_CPU_POWER)
		st.tocpu_mw = MINIMUM_CPU_POWER;
}

static void level_update(void)
{
	/* pmic.c low battery protect: 3250 / 3100 down, 3400 back up */
	if (st.vbat_mv && st.vbat_mv < POWER_INT2_VOLT)
		st.lbat_level = 2;
	else if (st.vbat_mv && st.vbat_mv < lbat_lv1_mv)
		st.lbat_level = max(st.lbat_level, 1);
	else if (st.vbat_mv > max_t(int, POWER_INT0_VOLT, lbat_lv1_mv + 150))
		st.lbat_level = 0;

	/* battery OC: discharge current over the vendor threshold */
	st.oc = -st.ibat_ma > POWER_BAT_OC_CURRENT_H;

	/* battery percent (no charger) */
	if (!st.charger && st.soc <= BAT_PERCENT_LINIT)
		st.low_percent = true;
	else if (st.charger || st.soc > BAT_PERCENT_LINIT)
		st.low_percent = false;
}

static void apply_budget(void)
{
	int budget = st.tocpu_mw, i, best = -1, cl;
	unsigned int perf = 0;

	if (st.lbat_level || st.oc || st.low_percent)
		budget = min(budget, PWRTHRO_MW);
	st.budget_mw = budget;

	for (i = 0; i < ARRAY_SIZE(dlpt_pwr_tbl); i++)
		if (dlpt_pwr_tbl[i].power <= budget &&
		    dlpt_pwr_tbl[i].perf > perf) {
			perf = dlpt_pwr_tbl[i].perf;
			best = i;
		}
	if (best < 0)
		best = ARRAY_SIZE(dlpt_pwr_tbl) - 1;
	st.row = best;

	for (cl = 0; cl < 3; cl++) {
		const struct dlpt_pwr_row *rw = &dlpt_pwr_tbl[best];
		unsigned int cap;
		struct cpufreq_policy *pol;

		/* row 0 is the unlimited configuration */
		if (best == 0)
			cap = FREQ_QOS_MAX_DEFAULT_VALUE;
		else if (rw->cl[cl].cores == 0 || rw->cl[cl].opp < 0)
			cap = 0;	/* lowest OPP; clamped by cpufreq */
		else
			cap = dlpt_freq_khz[cl][rw->cl[cl].opp];
		if (!enforce)
			cap = FREQ_QOS_MAX_DEFAULT_VALUE;

		if (!st.req_added[cl]) {
			pol = cpufreq_cpu_get(cluster_first_cpu[cl]);
			if (!pol && cl == 2)
				pol = cpufreq_cpu_get(9);
			if (!pol)
				continue;
			if (freq_qos_add_request(&pol->constraints,
						 &st.req[cl], FREQ_QOS_MAX,
						 cap) >= 0)
				st.req_added[cl] = true;
			cpufreq_cpu_put(pol);
			st.cap_khz[cl] = cap;
			continue;
		}
		if (cap != st.cap_khz[cl]) {
			freq_qos_update_request(&st.req[cl], cap);
			st.cap_khz[cl] = cap;
		}
	}
}

static const char *cap_str(int cl, char *b, size_t len)
{
	if (!st.req_added[cl])
		return "- (cpufreq policy not up yet)";
	if (st.cap_khz[cl] == FREQ_QOS_MAX_DEFAULT_VALUE)
		return "none";
	snprintf(b, len, "%u", st.cap_khz[cl]);
	return b;
}

static void dlpt_work(struct work_struct *w)
{
	char b0[16], b1[16], b2[16];
	int old_level, old_row;
	bool old_oc, old_per;

	mutex_lock(&st.lock);
	old_level = st.lbat_level;
	old_row = st.row;
	old_oc = st.oc;
	old_per = st.low_percent;

	read_battery();
	rac_sample();
	level_update();
	if (time_after_eq(jiffies, st.next_dlpt) || st.lbat_level != old_level) {
		dlpt_update();
		st.next_dlpt = jiffies + dlpt_period_s * HZ;
	}
	apply_budget();
	st.updates++;

	if (st.row != old_row || st.lbat_level != old_level ||
	    st.oc != old_oc || st.low_percent != old_per)
		pr_info("V %d mV I %d mA R %d mOhm Imix %d mA dlpt %d mW (cpu %d gpu %d -> %d) lbat %d oc %d per %d -> budget %d mW row %d caps %s/%s/%s kHz%s\n",
			st.vbat_mv, st.ibat_ma, rac_mohm(), st.imix_ma,
			st.dlpt_mw, st.cpu_mw, st.gpu_mw, st.tocpu_mw,
			st.lbat_level, st.oc, st.low_percent, st.budget_mw,
			dlpt_pwr_tbl[st.row].index,
			cap_str(0, b0, sizeof(b0)), cap_str(1, b1, sizeof(b1)),
			cap_str(2, b2, sizeof(b2)),
			enforce ? "" : " (report only)");
	mutex_unlock(&st.lock);

	queue_delayed_work(system_freezable_wq, &st.work,
			   msecs_to_jiffies(max(poll_ms, 50U)));
}

static int status_get(char *buf, const struct kernel_param *kp)
{
	char b0[16], b1[16], b2[16];
	int n;

	mutex_lock(&st.lock);
	n = sysfs_emit(buf,
		"vbat_mv %d\nibat_ma %d\nocv_mv %d\nsoc %d\ncharger %d\n"
		"rac_mohm %d (samples %d)\nimix_ma %d\ndlpt_mw %d\n"
		"cpu_mw %d\ngpu_mw %d\ntocpu_mw %d\n"
		"lbat_level %d\nbat_oc %d\nbat_percent_low %d\n"
		"budget_mw %d\nrow %d (perf %u power %u)\n"
		"cap_khz LL %s L %s B %s\nenforce %d\nupdates %lu\n",
		st.vbat_mv, st.ibat_ma, st.ocv_mv, st.soc, st.charger,
		rac_mohm(), st.rac_n, st.imix_ma, st.dlpt_mw,
		st.cpu_mw, st.gpu_mw, st.tocpu_mw,
		st.lbat_level, st.oc, st.low_percent,
		st.budget_mw, dlpt_pwr_tbl[st.row].index,
		dlpt_pwr_tbl[st.row].perf, dlpt_pwr_tbl[st.row].power,
		cap_str(0, b0, sizeof(b0)), cap_str(1, b1, sizeof(b1)),
		cap_str(2, b2, sizeof(b2)), enforce, st.updates);
	mutex_unlock(&st.lock);
	return n;
}

static const struct kernel_param_ops status_ops = { .get = status_get };
module_param_cb(status, &status_ops, NULL, 0444);
MODULE_PARM_DESC(status, "current readings, budget and caps");

static struct regmap *pmic;
static struct platform_device *pwrap_pdev;
static int uvlo_old = -1;	/* CHR_CON17 VTHL before we changed it */

static int vthl_mv(unsigned int v)
{
	return 2500 + 50 * (v & UVLO_VTHL_MASK);
}

/* vendor dlpt_notify_init: RG_UVLO_VTHL = POWER_UVLO_VOLT_LEVEL */
static void uvlo_init(void)
{
	struct device_node *np;
	unsigned int v, nv;

	if (!uvlo_mv)
		return;
	if (uvlo_mv < 2500 || uvlo_mv > 2900 || (uvlo_mv - 2500) % 50) {
		pr_warn("uvlo_mv %u out of range, UVLO left alone\n", uvlo_mv);
		return;
	}
	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6797-pwrap");
	if (!np)
		goto none;
	pwrap_pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pwrap_pdev)
		goto none;
	pmic = dev_get_regmap(&pwrap_pdev->dev, NULL);
	if (!pmic || regmap_read(pmic, MT6351_CHR_CON17, &v))
		goto none;
	nv = (uvlo_mv - 2500) / 50;
	if ((v & UVLO_VTHL_MASK) != nv) {
		if (regmap_update_bits(pmic, MT6351_CHR_CON17, UVLO_VTHL_MASK, nv))
			goto none;
		uvlo_old = v & UVLO_VTHL_MASK;
	}
	regmap_read(pmic, MT6351_CHR_CON17, &nv);
	pr_info("PMIC UVLO %d -> %d mV (CHR_CON17 0x%04x -> 0x%04x)\n",
		vthl_mv(v), vthl_mv(nv), v, nv);
	return;
none:
	pr_warn("no MT6351 regmap, UVLO left alone\n");
	pmic = NULL;
}

static void uvlo_exit(void)
{
	if (pmic && uvlo_old >= 0)
		regmap_update_bits(pmic, MT6351_CHR_CON17, UVLO_VTHL_MASK, uvlo_old);
	if (pwrap_pdev)
		put_device(&pwrap_pdev->dev);
}

static int __init dlpt_init(void)
{
	uvlo_init();
	mutex_init(&st.lock);
	st.rac_avg = rac_default_mohm;
	st.next_dlpt = jiffies;
	INIT_DELAYED_WORK(&st.work, dlpt_work);
	/*
	 * Freezable: the work stops before the devices suspend and runs again
	 * after resume. The charger state is read from the bq25890 over I2C;
	 * the vendor read everything from the PMIC (pwrap), which stays usable
	 * while suspending. Polling during system sleep is pointless anyway.
	 */
	queue_delayed_work(system_freezable_wq, &st.work, 0);
	pr_info("started (enforce %d, poll %u ms, DLPT every %u s, vendor limits 3250/3100 mV, %d mA, %d %%, %d mW)\n",
		enforce, poll_ms, dlpt_period_s, POWER_BAT_OC_CURRENT_H,
		BAT_PERCENT_LINIT, PWRTHRO_MW);
	return 0;
}

static void __exit dlpt_exit(void)
{
	int cl;

	cancel_delayed_work_sync(&st.work);
	uvlo_exit();
	for (cl = 0; cl < 3; cl++)
		if (st.req_added[cl])
			freq_qos_remove_request(&st.req[cl]);
	if (st.bat)
		power_supply_put(st.bat);
	if (st.chg)
		power_supply_put(st.chg);
}

module_init(dlpt_init);
module_exit(dlpt_exit);
MODULE_DESCRIPTION("MT6797 battery brown-out protection (vendor DLPT limits)");
MODULE_LICENSE("GPL");
