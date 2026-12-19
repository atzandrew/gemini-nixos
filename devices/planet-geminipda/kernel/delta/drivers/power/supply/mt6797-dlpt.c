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
 *      Imix = (VBAT - 3100 mV) / R_ac * 9 / 10           (charger present;
 *             the vendor reads ISENSE, the battery voltage, SWCHR_POWER_PATH)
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
 * Budget to limits (ppm_exact=1, default): as the vendor's
 * ppm_main_update_req_by_pwr() with PPM_USE_EFFICIENCY_TABLE, see
 * mt6797-dlpt-ppm.h. The CPU/GPU split uses real power (dynamic table power
 * / 58 % + leakage) and goes back to table units with the current ratio
 * (PPM_DLPT_ENHANCEMENT), and is redone on every CPU or GPU OPP change
 * (kicker_pbm_by_cpu/gpu). The GPU gets its own limit: its PBM share, and
 * 442.5 MHz on low battery level 2, over-current or low percent
 * (mt_gpufreq.c). The vendor's hardware OCP for the A72 is not used: in the
 * 3.18 source nothing enables it (BigiDVFSEnable_hp() is under #if 0).
 *
 * ppm_exact=0: the earlier, simpler lookup in cpu_tlp_power_tbl_SB, with no
 * GPU limit, for comparison.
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
 *   lowest OPP.
 * - Leakage: the vendor model (mt_static_power.c: efuse code from the LK
 *   devinfo, FF/TT/SS tables, voltage x temperature), but with the one
 *   soc-thermal temperature for every cluster and the GPU (the vendor reads
 *   a bank each). The modem (MD1/MD3) and flash terms are 0: neither is
 *   powered here, which is what the vendor's kicker_pbm_by_md(false) sets.
 *   Stock Android had the modem on, so it subtracted MD1 power as well.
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
#include <linux/pm_runtime.h>
#include <linux/nvmem-consumer.h>
#include <linux/pm_opp.h>
#include <linux/thermal.h>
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
#include "mt6797-dlpt-ppm.h"
#include "mt6797-dlpt-spower.h"

/* vendor constants (mt_pmic.h, mt_ppm_platform.h, pmic.c, mtk_cooler_atm.c) */
#define POWER_INT0_VOLT		3400
#define POWER_INT1_VOLT		3250
#define POWER_INT2_VOLT		3100
#define IMAX_MAX_VALUE		7000
#define POWER_BAT_OC_CURRENT_H	5950
#define BAT_PERCENT_LINIT	15
#define PWRTHRO_MW		600
#define MINIMUM_CPU_POWER	500
#define TABLE2REAL_PERCENT	58	/* DYNAMIC_TABLE2REAL_PERCENTAGE */
#define GPU_PROTECT_KHZ		442500	/* GPU_DVFS_FREQ5 */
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

static bool ppm_exact = true;
module_param(ppm_exact, bool, 0644);
MODULE_PARM_DESC(ppm_exact, "vendor PBM/PPM budget split and limits incl. the GPU (0 = simple table lookup)");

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

/*
 * Boot window for the A72. The vendor's HICA policy decides at run time
 * how far the A72 may go; the stock PPM dump on this unit shows HICA holding
 * cluster 2 at OPP index 9 (1495 MHz) in state 4L_LL. We have no HICA, so
 * the boot load sent the A72 straight to 2587 MHz at 1.20 V and the weak
 * battery browned out (-2660 mA, 3249 mV). Hold the A72 at boot_cap_b_khz
 * for boot_cap_s after DLPT starts, then lift it.
 */
static unsigned int boot_cap_s = 60;
module_param(boot_cap_s, uint, 0444);
MODULE_PARM_DESC(boot_cap_s, "seconds after start with the A72 capped at boot_cap_b_khz (0 = off)");

static unsigned int boot_cap_b_khz = 1495000;
module_param(boot_cap_b_khz, uint, 0444);
MODULE_PARM_DESC(boot_cap_b_khz, "A72 cap during the boot window (vendor HICA 4L_LL hold: OPP 9 = 1495 MHz)");

/*
 * Low-battery level hold: once VBAT went under the level-1 threshold the
 * level stays for at least this long, even if VBAT recovers above 3.4 V at
 * the next poll (it did 0.2 s later, the caps came off and the same dip
 * repeated). The vendor LBAT comparator is a debounced hardware interrupt;
 * this is the polled equivalent of not releasing on the first good sample.
 */
static unsigned int lbat_hold_ms = 5000;
module_param(lbat_hold_ms, uint, 0644);
MODULE_PARM_DESC(lbat_hold_ms, "keep a low-battery level at least this long after the last low sample");

static unsigned int rac_min_mohm = 200;
module_param(rac_min_mohm, uint, 0644);
MODULE_PARM_DESC(rac_min_mohm, "lower bound for the measured battery resistance");

#define RAC_SAMPLES	16
#define RAC_SETTLE_S	30

static struct {
	struct mutex lock;
	struct delayed_work work;
	struct delayed_work split_work;	/* redo the split after an OPP change */
	struct device *gpu;
	struct devfreq *gpu_df;
	bool ready;
	struct dev_pm_qos_request gpu_req;
	struct notifier_block gpu_nb;
	int opp[3], cores[3];		/* OPP index / online cores now */
	int lim[3];			/* ppm_limits() result */
	int leak_mw, togpu_mw, idx_power, real_power;
	int cl_leak[3], gpu_leak_mw, temp_c, uv[3];
	short sp[4][SP_LEN];		/* per-chip leakage: B, L, LL, GPU */
	int efuse_mw[4];
	bool sp_ok;
	struct thermal_zone_device *tz;
	unsigned int gpu_cap_khz;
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
	unsigned long updates, kicks;
	unsigned long lbat_low_at;	/* jiffies of the last sample under level 1 */
	unsigned long boot_until;	/* jiffies: end of the A72 boot window */
	bool boot_capped;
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

/* ---- vendor static power model (mt_static_power.c) ---- */
#define SP_MV(t, i)	((t)[i])
#define SP_DEG(t, j)	((t)[SP_VSIZE + (j) * (SP_VSIZE + 1)])
#define SP_MW(t, i, j)	((t)[SP_VSIZE + (j) * (SP_VSIZE + 1) + 1 + (i)])

static int sp_interp(int x1, int x2, int x3, int y1, int y2)
{
	if (x1 == x2)
		return (y1 + y2) / 2;
	return (x3 - x1) * (y2 - y1) / (x2 - x1) + y1;
}

/* sptab_lookup() + interpolate_2d() */
static int sp_lookup(const short *t, int mv, int deg)
{
	int i, x1, x2, y1, y2, c1, c2, p1, p2;

	mv = clamp(mv, 600, 1250);
	deg = clamp(deg, -20, 125);
	for (i = 0; i < SP_VSIZE && mv > SP_MV(t, i); i++)
		;
	if (i < SP_VSIZE && mv == SP_MV(t, i))
		x1 = x2 = i;
	else if (i == SP_VSIZE)
		x1 = SP_VSIZE - 2, x2 = SP_VSIZE - 1;
	else if (i == 0)
		x1 = 0, x2 = 1;
	else
		x1 = i - 1, x2 = i;
	for (i = 0; i < SP_TSIZE && deg > SP_DEG(t, i); i++)
		;
	if (i < SP_TSIZE && deg == SP_DEG(t, i))
		y1 = y2 = i;
	else if (i == SP_TSIZE)
		y1 = SP_TSIZE - 2, y2 = SP_TSIZE - 1;
	else if (i == 0)
		y1 = 0, y2 = 1;
	else
		y1 = i - 1, y2 = i;

	if (x1 == x2 && y1 == y2)
		return SP_MW(t, x1, y1);
	if (x1 == x2)
		return sp_interp(SP_DEG(t, y1), SP_DEG(t, y2), deg,
				 SP_MW(t, x1, y1), SP_MW(t, x1, y2));
	if (y1 == y2)
		return sp_interp(SP_MV(t, x1), SP_MV(t, x2), mv,
				 SP_MW(t, x1, y1), SP_MW(t, x2, y1));
	c1 = SP_MW(t, x1, y1);
	c2 = SP_MW(t, x1, y2);
	p1 = sp_interp(SP_DEG(t, y1), SP_DEG(t, y2), deg, c1, c2);
	c1 = SP_MW(t, x2, y1);
	c2 = SP_MW(t, x2, y2);
	p2 = sp_interp(SP_DEG(t, y1), SP_DEG(t, y2), deg, c1, c2);
	return sp_interp(SP_MV(t, x1), SP_MV(t, x2), mv, p1, p2);
}

#define V_OF_FUSE	1100
#define T_OF_FUSE	30

/* mt_spower_make_table(): place the chip between the FF/TT/SS tables */
static void sp_make(short *out, const short (*raw)[SP_LEN], int wat)
{
	int i, c = -1, c1, c2, k;
	const short *t1, *t2;

	for (i = 0; i < 3; i++) {
		c = sp_lookup(raw[i], V_OF_FUSE, T_OF_FUSE);
		if (wat >= c)
			break;
	}
	if (wat == c || i == 3 || i == 0) {
		memcpy(out, raw[i == 3 ? 2 : i], sizeof(raw[0]));
		return;
	}
	t1 = raw[i - 1];
	t2 = raw[i];
	c1 = sp_lookup(t1, V_OF_FUSE, T_OF_FUSE);
	c2 = sp_lookup(t2, V_OF_FUSE, T_OF_FUSE);
	memcpy(out, t1, sizeof(raw[0]));
	if (c1 == c2)
		return;
	for (k = 0; k < SP_TSIZE; k++)
		for (i = 0; i < SP_VSIZE; i++)
			SP_MW(out, i, k) = sp_interp(c1, c2, wat,
						     SP_MW(t1, i, k), SP_MW(t2, i, k));
}

static int nvmem_by_name(struct device *dev, const void *name)
{
	return sysfs_streq(dev_name(dev), name);
}

/* mt_spower_init(): efuse codes from the LK devinfo (get_devinfo_with_index) */
static void sp_init(void)
{
	/* devinfo index, shift, vendor default mW at 1.1 V: B, L, LL, GPU */
	static const struct { u8 idx, shift; u16 def; } f[4] = {
		{ 51, 8, 190 * V_OF_FUSE / 1000 },	/* P_OD1  */
		{ 57, 8, 46 * V_OF_FUSE / 1000 },	/* P_OD7  */
		{ 55, 24, 30 * V_OF_FUSE / 1000 },	/* P_OD5  */
		{ 53, 8, 55 * V_OF_FUSE / 1000 },	/* P_OD3  */
	};
	const short (*raw[4])[SP_LEN] = { sp_b, sp_l, sp_ll, sp_gpu };
	struct nvmem_device *nv;
	int i, code;
	u32 w;

	nv = nvmem_device_find("mtk-lk-devinfo", nvmem_by_name);
	for (i = 0; i < 4; i++) {
		code = 0;
		if (!IS_ERR_OR_NULL(nv) &&
		    nvmem_device_read(nv, f[i].idx * 4, 4, &w) == 4)
			code = (le32_to_cpu((__force __le32)w) >> f[i].shift) & 0xff;
		st.efuse_mw[i] = code ? sp_devinfo[code] * V_OF_FUSE / 1000 :
					f[i].def;
		sp_make(st.sp[i], raw[i], st.efuse_mw[i]);
	}
	if (!IS_ERR_OR_NULL(nv))
		nvmem_device_put(nv);
	st.sp_ok = true;
	pr_info("leakage at 1.1 V / 30 C (efuse%s): B %d L %d LL %d GPU %d mW\n",
		IS_ERR_OR_NULL(nv) ? " not found, vendor defaults" : "",
		st.efuse_mw[0], st.efuse_mw[1], st.efuse_mw[2], st.efuse_mw[3]);
}

static int temp_now(void)
{
	int t;

	if (!st.tz) {
		st.tz = thermal_zone_get_zone_by_name("soc-thermal");
		if (IS_ERR(st.tz))
			st.tz = NULL;
	}
	if (st.tz && !thermal_zone_get_temp(st.tz, &t))
		return t / 1000;
	return 40;	/* the vendor's fallback without CONFIG_THERMAL */
}

/* OPP voltage of a CPU or GPU device at @hz, in uV (0 = unknown) */
static int opp_uv(struct device *dev, unsigned long hz)
{
	struct dev_pm_opp *opp;
	int uv;

	if (!dev)
		return 0;
	opp = dev_pm_opp_find_freq_ceil(dev, &hz);
	if (IS_ERR(opp))
		return 0;
	uv = dev_pm_opp_get_voltage(opp);
	dev_pm_opp_put(opp);
	return uv;
}

/*
 * OPP and core count per cluster, and the power they mean: the power
 * index of ppm_find_pwr_idx() (with the vendor's "LL uses L's OPP" rebase,
 * ppm_main_update_req_by_pwr()), the real power of ppm_calc_total_power(),
 * and the leakage of mt_cpufreq_get_leakage_mw().
 */
static void cpu_state(void)
{
	static const int sp_of[3] = { 2, 1, 0 };	/* cluster -> st.sp[] */
	int cl, idx = 0, real = 0, leak = 0, deg = temp_now(), mv;

	st.temp_c = deg;
	for (cl = 0; cl < 3; cl++) {
		unsigned int cpu, online = 0, khz = 0;

		for (cpu = cluster_first_cpu[cl];
		     cpu < cluster_first_cpu[cl] + (cl == 2 ? 2 : 4); cpu++) {
			if (!cpu_online(cpu))
				continue;
			online++;
			khz = max(khz, cpufreq_quick_get(cpu));
		}
		st.cores[cl] = khz ? online : 0;
		st.opp[cl] = khz ? opp_idx(cl, khz) : 15;
		st.uv[cl] = khz ? opp_uv(get_cpu_device(cluster_first_cpu[cl]),
					 khz * 1000UL) : 0;
	}
	/* LL and L share one buck: both sit at the higher voltage */
	st.uv[0] = st.uv[1] = max(st.uv[0], st.uv[1]);

	for (cl = 0; cl < 3; cl++) {
		const struct dlpt_ref_row *t = &dlpt_ref_tbl[cl];
		int o = st.opp[cl], n = st.cores[cl], lkg, ro;

		if (!n) {
			st.cl_leak[cl] = 0;
			continue;
		}
		mv = st.uv[cl] / 1000;
		/* whole-cluster leakage; table leakage if the volt is unknown */
		lkg = (st.sp_ok && mv) ? sp_lookup(st.sp[sp_of[cl]], mv, deg) :
			(t->core_total[o] - t->core_dynamic[o]) * (cl == 2 ? 2 : 4);
		st.cl_leak[cl] = lkg;
		leak += lkg;
		real += (DIV_ROUND_UP(t->core_dynamic[o] * 100,
				      TABLE2REAL_PERCENT) +
			 lkg / (cl == 2 ? 2 : 4)) * n + t->l2[o];
		/* rebase: with L online, LL is costed at L's OPP */
		ro = (cl == 0 && st.cores[1]) ? st.opp[1] : o;
		idx += t->core_total[ro] * n + t->l2[ro];
	}
	st.idx_power = idx;
	st.real_power = real;
	st.leak_mw = leak;
}

static void dlpt_kick(void)
{
	/* 10 ms: schedutil's own rate; a pending kick covers later changes */
	if (st.ready)
		queue_delayed_work(system_freezable_wq, &st.split_work,
				   msecs_to_jiffies(10));
}

static int cpufreq_kick(struct notifier_block *nb, unsigned long ev, void *p)
{
	if (ev == CPUFREQ_POSTCHANGE && ppm_exact)
		dlpt_kick();
	return NOTIFY_OK;
}

static struct notifier_block cpufreq_nb = { .notifier_call = cpufreq_kick };

static int gpu_kick(struct notifier_block *nb, unsigned long ev, void *p)
{
	if (ev == DEVFREQ_POSTCHANGE && ppm_exact)
		dlpt_kick();
	return NOTIFY_DONE;
}

/* panfrost may probe after us: look until its devfreq is there */
static void gpu_find(void)
{
	struct device_node *np;
	struct devfreq *df;

	if (st.gpu_df)
		return;
	np = of_find_compatible_node(NULL, NULL, "arm,mali-t880");
	if (!np)
		return;
	df = devfreq_get_devfreq_by_node(np);
	of_node_put(np);
	if (IS_ERR_OR_NULL(df))
		return;
	if (dev_pm_qos_add_request(df->dev.parent, &st.gpu_req,
				   DEV_PM_QOS_MAX_FREQUENCY,
				   PM_QOS_MAX_FREQUENCY_DEFAULT_VALUE) < 0)
		return;
	st.gpu = get_device(df->dev.parent);
	st.gpu_df = df;
	st.gpu_cap_khz = 0;
	st.gpu_nb.notifier_call = gpu_kick;
	devfreq_register_notifier(df, &st.gpu_nb, DEVFREQ_TRANSITION_NOTIFIER);
}

static int gpu_power_now(void)
{
	unsigned long khz;
	int i;

	gpu_find();
	/* GPU powered off: the vendor reports 0 and the CPUs get it all */
	st.gpu_leak_mw = 0;
	if (!st.gpu_df || pm_runtime_suspended(st.gpu))
		return 0;
	khz = st.gpu_df->previous_freq / 1000;
	/* mt_gpufreq_get_leakage_mw(), STATIC_PWR_READY2USE */
	if (st.sp_ok) {
		int uv = opp_uv(st.gpu, khz * 1000UL);

		if (uv)
			st.gpu_leak_mw = sp_lookup(st.sp[3], uv / 1000, st.temp_c);
	}
	for (i = 0; i < ARRAY_SIZE(gpu_pwr); i++)
		if (khz >= gpu_pwr[i].khz)
			return gpu_pwr[i].mw;
	return gpu_pwr[ARRAY_SIZE(gpu_pwr) - 1].mw;
}

/* mt_gpufreq_set_power_limit_by_pbm() + low battery / OC / percent limits */
static void gpu_limit(void)
{
	unsigned int cap = 0;	/* 0 = none */
	int i;

	if (!st.gpu_df)
		return;
	if (ppm_exact && enforce) {
		if (st.gpu_mw) {
			for (i = 0; i < ARRAY_SIZE(gpu_pwr) - 1; i++)
				if (gpu_pwr[i].mw <= st.togpu_mw)
					break;
			if (i)
				cap = gpu_pwr[i].khz;
		}
		if ((st.lbat_level == 2 || st.oc || st.low_percent) &&
		    (!cap || cap > GPU_PROTECT_KHZ))
			cap = GPU_PROTECT_KHZ;
	}
	if (cap == st.gpu_cap_khz)
		return;
	st.gpu_cap_khz = cap;
	dev_pm_qos_update_request(&st.gpu_req,
				  cap ?: PM_QOS_MAX_FREQUENCY_DEFAULT_VALUE);
}

/* pmic.c get_dlpt_imix() / get_dlpt_imix_charging(), pbm ma_to_mw() */
static void dlpt_update(void)
{
	int r = rac_mohm(), imix, dlpt;

	if (st.charger)
		imix = (st.vbat_mv - POWER_INT2_VOLT) * 1000 / r * 9 / 10;
	else
		imix = -st.ibat_ma + (st.vbat_mv - POWER_INT2_VOLT) * 1000 / r;
	imix = clamp(imix, 1, IMAX_MAX_VALUE);
	st.imix_ma = imix;

	dlpt = imix * st.vbat_mv / 1000;
	st.dlpt_mw = dlpt;
}

/*
 * pbm_allocate_budget_manager(). The vendor redoes this on every CPU / GPU
 * OPP change; only Imix is a 10 s value. Splitting once per 10 s froze a
 * momentary ratio: taken just as the input boost put the GPU at 900 MHz,
 * with the CPUs still at their lowest OPPs, it held the A72 at 338-1001 MHz
 * for the next 10 s.
 */
static void split_budget(void)
{
	int dlpt = st.dlpt_mw, cpu, gpu, mult;

	cpu_state();
	st.gpu_mw = gpu = gpu_power_now();
	st.cpu_mw = cpu = ppm_exact ? st.real_power : st.idx_power;
	st.togpu_mw = 0;
	if (ppm_exact)
		dlpt = max(dlpt - st.leak_mw - st.gpu_leak_mw, 0);

	if (!gpu || !cpu) {
		st.tocpu_mw = max(dlpt, MINIMUM_CPU_POWER);
	} else {
		mult = dlpt * 1000 / (cpu + gpu);
		st.tocpu_mw = mult * cpu / 1000;
		st.togpu_mw = mult * gpu / 1000;
		if (st.tocpu_mw < MINIMUM_CPU_POWER) {
			st.tocpu_mw = MINIMUM_CPU_POWER;
			st.togpu_mw = max(dlpt - MINIMUM_CPU_POWER, 1);
		}
	}
	/* ppm_dlpt_pwr_budget_preprocess(): real mW -> table units */
	if (ppm_exact && cpu)
		st.tocpu_mw = DIV_ROUND_UP(st.tocpu_mw *
				DIV_ROUND_UP(st.idx_power * 100, cpu), 100);
}

static void level_update(void)
{
	/* pmic.c low battery protect: 3250 / 3100 down, 3400 back up */
	if (st.vbat_mv && st.vbat_mv < lbat_lv1_mv)
		st.lbat_low_at = jiffies;
	if (st.vbat_mv && st.vbat_mv < POWER_INT2_VOLT)
		st.lbat_level = 2;
	else if (st.vbat_mv && st.vbat_mv < lbat_lv1_mv)
		st.lbat_level = max(st.lbat_level, 1);
	else if (st.vbat_mv > max_t(int, POWER_INT0_VOLT, lbat_lv1_mv + 150) &&
		 time_after_eq(jiffies, st.lbat_low_at + msecs_to_jiffies(lbat_hold_ms)))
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
	/*
	 * PPM_DLPT_DEFAULT_MODE is HYBRID: ppm_set_ocp() with the A72 off
	 * hands a budget that would let it on to the table maximum (the A72's
	 * own OCP target is never armed: nothing enables OCP in the 3.18 tree).
	 */
	if (ppm_exact && !st.cores[2] && budget > 3957 &&
	    budget < dlpt_pwr_tbl[0].power)
		budget = budget > 3957 + 667 ? (int)dlpt_pwr_tbl[0].power : 3957;
	if (ppm_exact && st.idx_power)
		ppm_limits(budget, st.idx_power, st.opp, st.cores,
			   st.opp[1] <= st.lim[1], st.lim);
	gpu_limit();

	for (cl = 0; cl < 3; cl++) {
		const struct dlpt_pwr_row *rw = &dlpt_pwr_tbl[best];
		unsigned int cap;
		struct cpufreq_policy *pol;

		/* row 0 is the unlimited configuration */
		if (ppm_exact && st.idx_power)
			cap = st.lim[cl] ? dlpt_freq_khz[cl][st.lim[cl]] :
			      FREQ_QOS_MAX_DEFAULT_VALUE;
		else if (best == 0)
			cap = FREQ_QOS_MAX_DEFAULT_VALUE;
		else if (rw->cl[cl].cores == 0 || rw->cl[cl].opp < 0)
			cap = 0;	/* lowest OPP; clamped by cpufreq */
		else
			cap = dlpt_freq_khz[cl][rw->cl[cl].opp];
		if (cl == 2 && st.boot_capped) {
			if (time_before(jiffies, st.boot_until)) {
				cap = min(cap, boot_cap_b_khz);
			} else {
				st.boot_capped = false;
				pr_info("boot window over: A72 cap lifted\n");
			}
		}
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

static void dlpt_split_work(struct work_struct *w)
{
	mutex_lock(&st.lock);
	split_budget();
	apply_budget();
	st.kicks++;
	mutex_unlock(&st.lock);
}

static void dlpt_work(struct work_struct *w)
{
	char b0[16], b1[16], b2[16];
	int old_level, old_row;
	bool old_oc, old_per, periodic = false;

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
		periodic = true;
	}
	split_budget();
	apply_budget();
	st.updates++;

	/* the split moves with every OPP change: log rows on the 10 s tick only */
	if ((periodic && st.row != old_row) || st.lbat_level != old_level ||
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
		"exact %d idx_power %d real %d leak_mw %d (LL %d L %d B %d gpu %d) temp %d\n"
		"togpu_mw %d gpu_cap_khz %u kicks %lu\n"
		"lbat_level %d\nbat_oc %d\nbat_percent_low %d\n"
		"budget_mw %d\nrow %d (perf %u power %u)\n"
		"cap_khz LL %s L %s B %s\nenforce %d\nupdates %lu\n",
		st.vbat_mv, st.ibat_ma, st.ocv_mv, st.soc, st.charger,
		rac_mohm(), st.rac_n, st.imix_ma, st.dlpt_mw,
		st.cpu_mw, st.gpu_mw, st.tocpu_mw,
		ppm_exact, st.idx_power, st.real_power, st.leak_mw,
		st.cl_leak[0], st.cl_leak[1], st.cl_leak[2], st.gpu_leak_mw,
		st.temp_c, st.togpu_mw,
		st.gpu_cap_khz, st.kicks,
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

static unsigned int boot_capped_khz(void)
{
	return (boot_cap_s && boot_cap_b_khz) ? boot_cap_b_khz : 0;
}

static int __init dlpt_init(void)
{
	uvlo_init();
	mutex_init(&st.lock);
	st.rac_avg = rac_default_mohm;
	st.next_dlpt = jiffies;
	st.lbat_low_at = jiffies - msecs_to_jiffies(lbat_hold_ms) - 1;
	if (boot_cap_s && boot_cap_b_khz) {
		st.boot_until = jiffies + boot_cap_s * HZ;
		st.boot_capped = true;
	}
	INIT_DELAYED_WORK(&st.work, dlpt_work);
	INIT_DELAYED_WORK(&st.split_work, dlpt_split_work);
	sp_init();
	/*
	 * Freezable: the work stops before the devices suspend and runs again
	 * after resume. The charger state is read from the bq25890 over I2C;
	 * the vendor read everything from the PMIC (pwrap), which stays usable
	 * while suspending. Polling during system sleep is pointless anyway.
	 */
	st.ready = true;
	cpufreq_register_notifier(&cpufreq_nb, CPUFREQ_TRANSITION_NOTIFIER);
	queue_delayed_work(system_freezable_wq, &st.work, 0);
	pr_info("started (enforce %d, poll %u ms, DLPT every %u s, vendor limits 3250/3100 mV, %d mA, %d %%, %d mW; lbat hold %u ms, A72 <= %u kHz for %u s)\n",
		enforce, poll_ms, dlpt_period_s, POWER_BAT_OC_CURRENT_H,
		BAT_PERCENT_LINIT, PWRTHRO_MW, lbat_hold_ms,
		boot_capped_khz(), boot_cap_s);
	return 0;
}

static void __exit dlpt_exit(void)
{
	int cl;

	cpufreq_unregister_notifier(&cpufreq_nb, CPUFREQ_TRANSITION_NOTIFIER);
	cancel_delayed_work_sync(&st.work);
	if (st.gpu_df) {
		devfreq_unregister_notifier(st.gpu_df, &st.gpu_nb,
					    DEVFREQ_TRANSITION_NOTIFIER);
		dev_pm_qos_remove_request(&st.gpu_req);
		put_device(st.gpu);
	}
	cancel_delayed_work_sync(&st.split_work);
	uvlo_exit();
	for (cl = 0; cl < 3; cl++)
		if (st.req_added[cl])
			freq_qos_remove_request(&st.req[cl]);
	if (st.bat)
		power_supply_put(st.bat);
	if (st.chg)
		power_supply_put(st.chg);
}

/*
 * Built in (CONFIG_MT6797_DLPT=y), as the vendor's protection is (pmic.c,
 * CONFIG_MTK_PMIC=y, fs_initcall; low_battery_protect_init /
 * dlpt_notify_init at PMIC probe): it must run before the boot load does,
 * not when systemd loads modules. late_initcall_sync: after the pwrap
 * regmap (UVLO), the gauge (late_initcall) and cpufreq. As a module this is
 * plain module_init.
 */
late_initcall_sync(dlpt_init);
module_exit(dlpt_exit);
MODULE_DESCRIPTION("MT6797 battery brown-out protection (vendor DLPT limits)");
MODULE_LICENSE("GPL");
