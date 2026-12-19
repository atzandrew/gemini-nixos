// SPDX-License-Identifier: GPL-2.0
/*
 * Gemini PDA: raise the CPU and GPU floors on user input, the way the stock
 * Android power HAL did.
 *
 * Stock (/vendor/etc/powerscntbl.cfg) on MTK_POWER_HINT_PROCESS_CREATE,
 * ACT_SWITCH, PACK_SWITCH and GAME_LAUNCH: every cluster's minimum frequency
 * to its maximum (CMD_SET_CLUSTER_CPU_FREQ_MIN 0/1/2 = 2000000 / 2500000 /
 * 3000000 kHz, i.e. "top OPP"), all cores on, VCORE high and the HICA big
 * limit lifted (CMD_SET_PPM_LIMIT_BIG 0). The touch path used the
 * interactive governor's boostpulse with hispeed_freq = 1950000
 * (/vendor/etc/powercontable.cfg) and the GPU DVFS "input boost". Linux has
 * no app-launch hints, but every launch and switch starts with a tap or a
 * key press, so:
 *
 *  - press (touch down, key down): all three clusters' floor = their top
 *    OPP and the GPU floor = its top OPP, for press_ms;
 *  - while a finger moves: the L cluster floor = hispeed_khz for move_ms.
 *
 * Floors are cpufreq FREQ_QOS_MIN requests (and a devfreq PM QoS minimum
 * for the GPU), so maximum caps from DLPT or thermal still win: cpufreq
 * clamps min to max.
 *
 * Big-core limit, also as stock: outside those scenarios the vendor HICA
 * policy kept the A72 limited (/vendor/etc/powercontable.cfg
 * hica_is_limit_big_freq normal value 1; the stock PPM dump shows cluster
 * 2 held at OPP 9 = 1495 MHz) and lifted it only for the launch/switch
 * hints (CMD_SET_PPM_LIMIT_BIG 0). Running the A72 free at 2587 MHz under
 * the Plasma start-up load took soc-thermal past its 105 C critical trip
 * within ~2 s, before the 85 C passive trip could throttle (two
 * shutdowns on 2026-12-15). So the A72 has a FREQ_QOS_MAX of
 * big_limit_khz, lifted only during the press window.
 */
#include <linux/cpufreq.h>
#include <linux/devfreq.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

static unsigned int press_ms = 1000;
module_param(press_ms, uint, 0644);
MODULE_PARM_DESC(press_ms, "full boost after a touch down or key press (ms; 0 = off)");

static unsigned int move_ms = 200;
module_param(move_ms, uint, 0644);
MODULE_PARM_DESC(move_ms, "L-cluster hispeed floor after finger movement (ms; 0 = off)");

static unsigned int hispeed_khz = 1950000;
module_param(hispeed_khz, uint, 0644);
MODULE_PARM_DESC(hispeed_khz, "L-cluster floor while dragging (stock interactive hispeed_freq)");

static unsigned int big_limit_khz = 1495000;
module_param(big_limit_khz, uint, 0644);
MODULE_PARM_DESC(big_limit_khz, "A72 cap outside the press window (stock HICA big limit: OPP 9 = 1495 MHz; 0 = no cap)");

static bool gpu = true;
module_param(gpu, bool, 0644);
MODULE_PARM_DESC(gpu, "also raise the GPU floor on a press (stock gpufreq input boost)");

static unsigned long stat_presses, stat_moves;
module_param(stat_presses, ulong, 0444);
module_param(stat_moves, ulong, 0444);

#define NCL 3
static const unsigned int cl_cpu[NCL] = { 0, 4, 8 };

enum { LVL_NONE, LVL_MOVE, LVL_PRESS };

static struct {
	struct freq_qos_request req[NCL];
	bool added[NCL];
	struct freq_qos_request big_req;	/* A72 maximum (HICA-like) */
	bool big_added;
	struct dev_pm_qos_request gpu_req;
	bool gpu_added;
	struct device *gpu_dev;
	int level;
	unsigned long until_press, until_move;	/* jiffies */
	struct work_struct apply;
	struct delayed_work expire;
	spinlock_t lock;
} b;

static unsigned int top_khz(struct cpufreq_policy *pol)
{
	return pol->cpuinfo.max_freq;	/* includes boost OPPs only if enabled */
}

/* process context: set the floors for the current level */
static void boost_apply(struct work_struct *w)
{
	unsigned long now = jiffies, flags, next = 0;
	int lvl, cl;

	spin_lock_irqsave(&b.lock, flags);
	if (time_before(now, b.until_press))
		lvl = LVL_PRESS, next = b.until_press;
	else if (time_before(now, b.until_move))
		lvl = LVL_MOVE, next = b.until_move;
	else
		lvl = LVL_NONE;
	b.level = lvl;
	spin_unlock_irqrestore(&b.lock, flags);

	for (cl = 0; cl < NCL; cl++) {
		struct cpufreq_policy *pol = cpufreq_cpu_get(cl_cpu[cl]);
		unsigned int floor = FREQ_QOS_MIN_DEFAULT_VALUE;

		if (!pol && cl == 2)
			pol = cpufreq_cpu_get(9);
		if (!pol)
			continue;
		if (lvl == LVL_PRESS)
			floor = top_khz(pol);
		else if (lvl == LVL_MOVE && cl == 1)
			floor = min(hispeed_khz, top_khz(pol));
		if (!b.added[cl]) {
			if (freq_qos_add_request(&pol->constraints, &b.req[cl],
						 FREQ_QOS_MIN, floor) >= 0)
				b.added[cl] = true;
		} else {
			freq_qos_update_request(&b.req[cl], floor);
		}
		if (cl == 2) {
			unsigned int lim = READ_ONCE(big_limit_khz);
			s32 cap = (lvl == LVL_PRESS || !lim) ?
				  FREQ_QOS_MAX_DEFAULT_VALUE : lim;

			if (!b.big_added) {
				if (freq_qos_add_request(&pol->constraints, &b.big_req,
							 FREQ_QOS_MAX, cap) >= 0)
					b.big_added = true;
			} else {
				freq_qos_update_request(&b.big_req, cap);
			}
		}
		cpufreq_cpu_put(pol);
	}

	if (b.gpu_dev) {
		s32 gfloor = (lvl == LVL_PRESS && READ_ONCE(gpu)) ?
			     PM_QOS_MAX_FREQUENCY_DEFAULT_VALUE : PM_QOS_MIN_FREQUENCY_DEFAULT_VALUE;

		if (!b.gpu_added) {
			if (dev_pm_qos_add_request(b.gpu_dev, &b.gpu_req,
						   DEV_PM_QOS_MIN_FREQUENCY, gfloor) >= 0)
				b.gpu_added = true;
		} else {
			dev_pm_qos_update_request(&b.gpu_req, gfloor);
		}
	}

	if (lvl != LVL_NONE)
		mod_delayed_work(system_wq, &b.expire, max_t(long, next - now, 1));
}

static void boost_expire(struct work_struct *w)
{
	boost_apply(NULL);
}

static void boost_kick(int lvl)
{
	unsigned long now = jiffies, flags;
	bool raise = false;

	spin_lock_irqsave(&b.lock, flags);
	if (lvl == LVL_PRESS && press_ms) {
		b.until_press = now + msecs_to_jiffies(press_ms);
		raise = b.level < LVL_PRESS;
		stat_presses++;
	} else if (lvl == LVL_MOVE && move_ms) {
		b.until_move = now + msecs_to_jiffies(move_ms);
		raise = b.level < LVL_MOVE;
		stat_moves++;
	}
	spin_unlock_irqrestore(&b.lock, flags);
	if (raise)
		schedule_work(&b.apply);
	/* otherwise the running window is extended; expire re-checks */
}

static void ib_event(struct input_handle *handle, unsigned int type,
		     unsigned int code, int value)
{
	if (type == EV_KEY && value == 1)
		boost_kick(LVL_PRESS);		/* BTN_TOUCH down or a key */
	else if (type == EV_ABS && (code == ABS_MT_POSITION_X ||
				    code == ABS_MT_POSITION_Y))
		boost_kick(LVL_MOVE);
}

static int ib_connect(struct input_handler *handler, struct input_dev *dev,
		      const struct input_device_id *id)
{
	struct input_handle *handle;
	int ret;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;
	handle->dev = dev;
	handle->handler = handler;
	handle->name = "gemini-input-boost";
	ret = input_register_handle(handle);
	if (ret)
		goto err_free;
	ret = input_open_device(handle);
	if (ret)
		goto err_unregister;
	pr_info("gemini-input-boost: %s\n", dev->name);
	return 0;
err_unregister:
	input_unregister_handle(handle);
err_free:
	kfree(handle);
	return ret;
}

static void ib_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

/* touchscreens (direct MT) and keyboards; not switches, not the lid */
static const struct input_device_id ib_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_ABSBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = { [BIT_WORD(ABS_MT_POSITION_X)] = BIT_MASK(ABS_MT_POSITION_X) },
	},
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_KEYBIT,
		.evbit = { BIT_MASK(EV_KEY) },
		.keybit = { [BIT_WORD(KEY_A)] = BIT_MASK(KEY_A) },
	},
	{ }
};
MODULE_DEVICE_TABLE(input, ib_ids);

static struct input_handler ib_handler = {
	.event		= ib_event,
	.connect	= ib_connect,
	.disconnect	= ib_disconnect,
	.name		= "gemini-input-boost",
	.id_table	= ib_ids,
};

static void gpu_find(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "mediatek,mt6797-mali");
	struct platform_device *pdev;

	if (!np)
		np = of_find_compatible_node(NULL, NULL, "arm,mali-t880");
	if (!np)
		return;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (pdev)
		b.gpu_dev = &pdev->dev;	/* reference dropped at exit */
}

static int __init ib_init(void)
{
	spin_lock_init(&b.lock);
	INIT_WORK(&b.apply, boost_apply);
	INIT_DELAYED_WORK(&b.expire, boost_expire);
	gpu_find();
	pr_info("gemini-input-boost: press %u ms (all clusters + GPU to top, A72 limit lifted), move %u ms (L >= %u kHz), A72 limit %u kHz otherwise, gpu %s\n",
		press_ms, move_ms, hispeed_khz, big_limit_khz,
		b.gpu_dev ? dev_name(b.gpu_dev) : "none");
	schedule_work(&b.apply);	/* put the A72 limit in place now */
	return input_register_handler(&ib_handler);
}

static void __exit ib_exit(void)
{
	int cl;

	input_unregister_handler(&ib_handler);
	cancel_work_sync(&b.apply);
	cancel_delayed_work_sync(&b.expire);
	for (cl = 0; cl < NCL; cl++)
		if (b.added[cl])
			freq_qos_remove_request(&b.req[cl]);
	if (b.big_added)
		freq_qos_remove_request(&b.big_req);
	if (b.gpu_added)
		dev_pm_qos_remove_request(&b.gpu_req);
	if (b.gpu_dev)
		put_device(b.gpu_dev);
}

module_init(ib_init);
module_exit(ib_exit);
MODULE_DESCRIPTION("Gemini PDA: stock-style CPU/GPU floor on user input (MTK power HAL scenarios)");
MODULE_LICENSE("GPL");
