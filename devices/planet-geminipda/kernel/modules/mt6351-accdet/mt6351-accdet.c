// SPDX-License-Identifier: GPL-2.0
/*
 * mt6351-accdet.c — MT6351 ACCDET (3.5 mm headset jack detection) for the
 * Planet Gemini PDA (MT6797 + MT6351), mainline 6.6.
 *
 * A port of the stock vendor driver (Android 3.18,
 * drivers/misc/mediatek/accdet/mt6797/accdet.c, built on the Gemini with
 * CONFIG_MTK_ACCDET=y + CONFIG_ACCDET_EINT_IRQ=y): the PMIC's own ACCDET
 * EINT comparator detects the plug (not the AP GPIO92/EINT15 that the
 * board DTS also lists for the CONFIG_ACCDET_EINT variant), and the ACCDET
 * A/B comparators + MIC bias PWM tell a headset with mic from 3-pole
 * headphones and read the headset buttons through the PMIC AUXADC.
 * Register writes, their order and all values are the vendor's; see
 * docs/geminipda-jack-detect.md for the side-by-side table.
 *
 * Differences from the vendor driver (the reasons are in the doc):
 *  - Trigger: the vendor gets the PMIC interrupt (INT_STATUS0 bit 12
 *    ACCDET / bit 13 ACCDET_EINT) via pwrap EINT -> pmic_thread ->
 *    callback. Mainline has no PMIC IRQ path on MT6797 (same reason
 *    mt6351-keys polls), so a delayed work polls ACCDET_IRQ_STS
 *    (ACCDET_CON12) every poll_ms and runs the vendor accdet_irq_handler()
 *    when its IRQ/EINT bits are set; then INT_STATUS0 bits 12/13 are
 *    W1C-acked like the vendor pmic_int_handler() does.
 *  - Reporting: the Android "h2w" switch class does not exist in mainline;
 *    the state goes to an input device (SW_HEADPHONE_INSERT,
 *    SW_MICROPHONE_INSERT + the vendor's 4 headset keys, device name
 *    "ACCDET" as stock) and to phantom ALSA jack controls
 *    "Headphone Jack" / "Headset Mic Jack" on the mt6797-mt6351 card
 *    (what PipeWire/PulseAudio read for port availability).
 *  - Wake locks -> wakeup sources; the vendor ioctl/cdev/debug thread are
 *    dropped; sysfs "state" (vendor h2w numbers) and "registers" remain.
 *  - AUXADC offset: the vendor reads it from the PMIC OTP (efuse engine
 *    writes); not done here, module param auxadc_offset_mv (default 0).
 *
 * DT: "mediatek,mt6351-accdet" child of the pwrap node, with the vendor
 * property names/values. Without a DT node (the image flashed today) the
 * module instantiates the device itself under pwrap with the vendor DTS
 * values, so it can be tested by insmod alone.
 */
#include <linux/delay.h>
#include <linux/input.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regmap.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <sound/core.h>
#include <sound/jack.h>
#include <sound/soc.h>

/* ---- MT6351 registers (vendor mach/upmu_hw.h, reg_accdet.h) ---- */
#define TOP_CKPDN_SET		0x0248	/* TOP_CKPDN_CON2_SET */
#define TOP_CKPDN_CLR		0x024a	/* TOP_CKPDN_CON2_CLR */
#define TOP_RST_ACCDET_SET	0x02aa	/* TOP_RST_CON0_SET */
#define TOP_RST_ACCDET_CLR	0x02ac	/* TOP_RST_CON0_CLR */
#define INT_CON_ACCDET		0x02c2	/* INT_CON0 */
#define INT_CON_ACCDET_SET	0x02c4
#define INT_CON_ACCDET_CLR	0x02c6
#define INT_STATUS_ACCDET	0x02e0	/* INT_STATUS0, W1C */
#define ACCDET_MICBIAS_REG	0x0d1c	/* AUDENC_ANA_CON10 */
#define ACCDET_ADC_REG		0x0d1e	/* AUDENC_ANA_CON11 */
#define ACCDET_AUXADC_REG	0x0e0a	/* AUXADC_ADC5 */
#define ACCDET_AUXADC_CTL_SET	0x0e98	/* AUXADC_RQST0_SET */
#define ACCDET_AUXADC_AUTO_SPL	0x0ed8	/* AUXADC_ACCDET */
#define ACCDET_RSV		0x0f46	/* ACCDET_CON0 */
#define ACCDET_CTRL		0x0f48	/* CON1 */
#define ACCDET_STATE_SWCTRL	0x0f4a	/* CON2 */
#define ACCDET_PWM_WIDTH	0x0f4c	/* CON3 */
#define ACCDET_PWM_THRESH	0x0f4e	/* CON4 */
#define ACCDET_EN_DELAY_NUM	0x0f50	/* CON5 */
#define ACCDET_DEBOUNCE0	0x0f52	/* CON6 */
#define ACCDET_DEBOUNCE1	0x0f54	/* CON7 */
#define ACCDET_DEBOUNCE2	0x0f56	/* CON8 */
#define ACCDET_DEBOUNCE3	0x0f58	/* CON9 */
#define ACCDET_DEBOUNCE4	0x0f5a	/* CON10 */
#define ACCDET_DEFAULT_STATE_RG	0x0f5c	/* CON11 */
#define ACCDET_IRQ_STS		0x0f5e	/* CON12 */
#define ACCDET_CONTROL_RG	0x0f60	/* CON13 */
#define ACCDET_STATE_RG		0x0f62	/* CON14 */
#define ACCDET_EINT_CTL		0x0f64	/* CON15 */
#define ACCDET_EINT_PWM_DELAY	0x0f66	/* CON16 */
#define ACCDET_RSV_CON1		0x0f74	/* CON24, last of the dump range */

/* values (vendor reg_accdet.h) */
#define ACCDET_DATA_READY	BIT(15)
#define ACCDET_CH_REQ_EN	BIT(5)
#define ACCDET_DATA_MASK	0x0fff
#define ACCDET_EINT_CON_EN	BIT(11)
#define ACCDET_ENABLE		BIT(0)
#define ACCDET_EINT_EN		BIT(2)
#define ACCDET_EINT_PWM_EN	BIT(3)
#define ACCDET_RESET		BIT(4)
#define IRQ_CLR_BIT		0x100
#define IRQ_EINT_CLR_BIT	0x400
#define IRQ_STATUS_BIT		BIT(0)
#define EINT_IRQ_STATUS_BIT	BIT(2)
#define EINT_IRQ_DE_OUT		0x00	/* 1 ms */
#define EINT_IRQ_DE_IN		0x60	/* 256 ms */
#define EINT_PWM_THRESH		0x400
#define EINT_IRQ_POL		BIT(15)	/* EINT_IRQ_POL_HIGH/LOW */
#define RG_ACCDET_IRQ		BIT(12)	/* INT_CON0 / INT_STATUS0 */
#define RG_ACCDET_EINT_IRQ	BIT(13)
#define RG_ACCDET_CLK		BIT(9)	/* TOP_CKPDN_CON2 */
#define ACCDET_SWCTRL_EN	0x07
#define ACCDET_SWCTRL_IDLE_EN	(0x07 << 4)
#define ACCDET_DE4		0x42	/* 2 ms */
#define ACCDET_AUXADC_AUTO_SET	BIT(0)
#define REGISTER_VALUE(x)	((x) - 1)

#define ACCDET_TIME_OUT_US	400
#define MICBIAS_DISABLE_TIMER	(6 * HZ)

/* vendor accdet.h enums */
enum { NO_DEVICE = 0, HEADSET_MIC = 1, HEADSET_NO_MIC = 2 };
enum { PLUG_OUT = 0, MIC_BIAS = 1, HOOK_SWITCH = 2, STAND_BY = 4 };
#define EINT_PIN_PLUG_IN	1
#define EINT_PIN_PLUG_OUT	0
#define NO_KEY	0x0
#define UP_KEY	0x01
#define MD_KEY	0x02
#define DW_KEY	0x04
#define AS_KEY	0x08

static const char * const status_str[] = {
	[PLUG_OUT] = "Plug_out", [MIC_BIAS] = "Headset_plug_in",
	[HOOK_SWITCH] = "Hook_switch", [3] = "?", [STAND_BY] = "Stand_by",
};
static const char * const report_str[] = {
	"No_device", "Headset_mic", "Headset_no_mic",
};

static unsigned int poll_ms = 100;
module_param(poll_ms, uint, 0644);
MODULE_PARM_DESC(poll_ms, "ACCDET_IRQ_STS poll period in ms (no PMIC IRQ in mainline)");

static bool alsa_jack = true;
module_param(alsa_jack, bool, 0444);
MODULE_PARM_DESC(alsa_jack, "add Headphone/Headset Mic jack controls to the mt6797-mt6351 card");

static int auxadc_offset_mv;
module_param(auxadc_offset_mv, int, 0644);
MODULE_PARM_DESC(auxadc_offset_mv, "key ADC offset (vendor: from PMIC efuse), mV");

struct accdet_settings {	/* vendor struct headset_mode_settings */
	u32 pwm_width, pwm_thresh, fall_delay, rise_delay;
	u32 debounce0, debounce1, debounce3;
};

struct accdet {
	struct device *dev;
	struct regmap *map;
	struct input_dev *input;
	struct snd_card *card;
	struct snd_jack *jack;
	struct device *sound_dev;

	struct accdet_settings s;
	u32 mic_mode_vol, plugout_debounce, mic_mode;
	u32 three_key[3];	/* mid, up, down (mV) */
	bool eint_level_high;	/* vendor accdet_eint_type */

	struct workqueue_struct *wq, *eint_wq, *disable_wq;
	struct work_struct work, eint_work, disable_work;
	struct delayed_work poll_work;
	struct timer_list micbias_timer;
	struct mutex sync_lock;	/* vendor accdet_eint_irq_sync_mutex */
	struct wakeup_source *irq_ws, *timer_ws;

	int accdet_status, cable_type, cur_key, button_status, reported;
	int cur_eint_state, eint_sync;
	bool irq_clr_flag, first;
	u32 pre_state_swctrl;
	unsigned int events;
	bool stopping;
};

static struct platform_device *self_pdev;	/* instantiated without DT */

static u32 rd(struct accdet *a, unsigned int reg)
{
	unsigned int v = 0;

	if (regmap_read(a->map, reg, &v))
		dev_err_ratelimited(a->dev, "pwrap read %04x failed\n", reg);
	return v;
}

static void wr(struct accdet *a, unsigned int reg, u32 val)
{
	if (regmap_write(a->map, reg, val & 0xffff))
		dev_err_ratelimited(a->dev, "pwrap write %04x failed\n", reg);
}

/* vendor while (status && accdet_timeout_ns(start, 400 us)) ; */
static void wait_bit_clear(struct accdet *a, unsigned int reg, u32 bit)
{
	ktime_t end = ktime_add_us(ktime_get(), ACCDET_TIME_OUT_US);

	while ((rd(a, reg) & bit) && ktime_before(ktime_get(), end))
		udelay(10);
}

/* ---------------- reporting (vendor switch_set_state / keys) ---------- */

static void report_state(struct accdet *a, int cable)
{
	bool hp = cable == HEADSET_MIC || cable == HEADSET_NO_MIC;
	bool mic = cable == HEADSET_MIC;

	input_report_switch(a->input, SW_HEADPHONE_INSERT, hp);
	input_report_switch(a->input, SW_MICROPHONE_INSERT, mic);
	input_sync(a->input);
	if (a->jack)
		snd_jack_report(a->jack, (hp ? SND_JACK_HEADPHONE : 0) |
					 (mic ? SND_JACK_MICROPHONE : 0));
	if (cable != a->reported) {
		a->events++;
		dev_info(a->dev, "cable type: %s\n", report_str[cable]);
		a->reported = cable;
	}
}

static void send_key_event(struct accdet *a, int keycode, int flag)
{
	static const struct { int k; unsigned int code; } map[] = {
		{ DW_KEY, KEY_VOLUMEDOWN }, { UP_KEY, KEY_VOLUMEUP },
		{ MD_KEY, KEY_PLAYPAUSE }, { AS_KEY, KEY_VOICECOMMAND },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(map); i++) {
		if (map[i].k != keycode)
			continue;
		input_report_key(a->input, map[i].code, flag);
		input_sync(a->input);
		dev_dbg(a->dev, "key %u %d\n", map[i].code, flag);
	}
}

/* ---------------- vendor helpers ---------------- */

static int accdet_adc_mv(struct accdet *a)	/* Accdet_PMIC_IMM_GetOneChannelValue */
{
	int tries = 20, mv;
	u32 v;

	wr(a, ACCDET_AUXADC_CTL_SET, ACCDET_CH_REQ_EN);
	usleep_range(3000, 3500);			/* vendor mdelay(3) */
	while (!((v = rd(a, ACCDET_AUXADC_REG)) & ACCDET_DATA_READY) && --tries)
		usleep_range(500, 1000);		/* vendor: unbounded spin */
	if (!tries) {
		dev_warn(a->dev, "AUXADC ACCDET channel not ready\n");
		return -1;
	}
	mv = (v & ACCDET_DATA_MASK) * 1800 / 4096 - auxadc_offset_mv;
	dev_dbg(a->dev, "MIC voltage %d mV\n", mv);
	return mv;
}

static int key_check(struct accdet *a, int b)	/* three-key variant */
{
	if (b < a->three_key[2] && b >= a->three_key[1])
		return DW_KEY;
	else if (b < a->three_key[1] && b >= a->three_key[0])
		return UP_KEY;
	else if (b < a->three_key[0])
		return MD_KEY;
	return NO_KEY;
}

static void multi_key_detection(struct accdet *a, int current_status)
{
	if (current_status == 0) {
		int mv = accdet_adc_mv(a);

		a->cur_key = mv < 0 ? NO_KEY : key_check(a, mv);
	}
	msleep(30);
	if (!(rd(a, ACCDET_IRQ_STS) & EINT_IRQ_STATUS_BIT) || a->eint_sync)
		send_key_event(a, a->cur_key, !current_status);
	else
		a->cur_key = NO_KEY;	/* plug-out side effect, don't report */
	if (current_status)
		a->cur_key = NO_KEY;
}

static void clear_accdet_interrupt(struct accdet *a)
{
	wr(a, ACCDET_IRQ_STS, (rd(a, ACCDET_IRQ_STS) & 0x8000) | IRQ_CLR_BIT);
}

static void clear_accdet_eint_interrupt(struct accdet *a)
{
	wr(a, ACCDET_IRQ_STS, (rd(a, ACCDET_IRQ_STS) & 0x8000) | IRQ_EINT_CLR_BIT);
}

static void headset_plug_out(struct accdet *a)
{
	a->accdet_status = PLUG_OUT;
	a->cable_type = NO_DEVICE;
	if (a->cur_key) {
		send_key_event(a, a->cur_key, 0);
		a->cur_key = 0;
	}
	report_state(a, a->cable_type);
}

static void enable_accdet(struct accdet *a, u32 state_swctrl)
{
	wr(a, TOP_CKPDN_CLR, RG_ACCDET_CLK);
	wr(a, ACCDET_STATE_SWCTRL, rd(a, ACCDET_STATE_SWCTRL) | state_swctrl);
	wr(a, ACCDET_CTRL, rd(a, ACCDET_CTRL) | ACCDET_ENABLE);
}

static void disable_accdet(struct accdet *a)	/* CONFIG_ACCDET_EINT_IRQ */
{
	int n = 0;

	wr(a, INT_CON_ACCDET_CLR, RG_ACCDET_IRQ);
	clear_accdet_interrupt(a);
	udelay(200);
	mutex_lock(&a->sync_lock);
	while ((rd(a, ACCDET_IRQ_STS) & IRQ_STATUS_BIT) && n++ < 50)
		msleep(20);		/* vendor: unbounded */
	wr(a, ACCDET_IRQ_STS, rd(a, ACCDET_IRQ_STS) & ~IRQ_CLR_BIT);
	mutex_unlock(&a->sync_lock);
	a->pre_state_swctrl = rd(a, ACCDET_STATE_SWCTRL);
	wr(a, ACCDET_STATE_SWCTRL, ACCDET_EINT_PWM_EN);
	wr(a, ACCDET_CTRL, rd(a, ACCDET_CTRL) & ~ACCDET_ENABLE);
}

/* vendor accdet_init(), CONFIG_ACCDET_EINT_IRQ branches */
static void accdet_init(struct accdet *a)
{
	u32 v;

	wr(a, TOP_CKPDN_CLR, RG_ACCDET_CLK);
	wr(a, TOP_RST_ACCDET_SET, ACCDET_RESET);
	wr(a, TOP_RST_ACCDET_CLR, ACCDET_RESET);
	wr(a, ACCDET_PWM_WIDTH, REGISTER_VALUE(a->s.pwm_width));
	wr(a, ACCDET_PWM_THRESH, REGISTER_VALUE(a->s.pwm_thresh));
	wr(a, ACCDET_STATE_SWCTRL, 0x07);
	wr(a, ACCDET_EN_DELAY_NUM, a->s.fall_delay << 15 | a->s.rise_delay);
	wr(a, ACCDET_DEBOUNCE0, a->s.debounce0);
	wr(a, ACCDET_DEBOUNCE1, a->s.debounce1);
	wr(a, ACCDET_DEBOUNCE3, a->s.debounce3);
	wr(a, ACCDET_DEBOUNCE4, ACCDET_DE4);

	if (a->cur_eint_state == EINT_PIN_PLUG_OUT && a->eint_level_high) {
		wr(a, ACCDET_IRQ_STS, rd(a, ACCDET_IRQ_STS) | EINT_IRQ_POL);
		if (a->first) {	/* set PMIC EINT default value */
			wr(a, ACCDET_CTRL, rd(a, ACCDET_CTRL) | BIT(3));
			mdelay(2);
			v = rd(a, ACCDET_DEFAULT_STATE_RG);
			wr(a, ACCDET_DEFAULT_STATE_RG, (v | BIT(14)) & 0x4333);
			mdelay(2);
			wr(a, ACCDET_CTRL, rd(a, ACCDET_CTRL) & ~BIT(3));
		}
	}

	/* enable INT */
	wr(a, ACCDET_IRQ_STS, rd(a, ACCDET_IRQ_STS) & ~IRQ_EINT_CLR_BIT);
	wr(a, INT_CON_ACCDET_SET, RG_ACCDET_IRQ);
	wr(a, INT_CON_ACCDET_SET, RG_ACCDET_EINT_IRQ);

	/* analog */
	wr(a, ACCDET_ADC_REG, rd(a, ACCDET_ADC_REG) | 0xf);
	wr(a, ACCDET_MICBIAS_REG, rd(a, ACCDET_MICBIAS_REG) |
				  (a->mic_mode_vol << 4) | 0x80);
	wr(a, ACCDET_RSV, 0x0010);
	wr(a, ACCDET_ADC_REG, rd(a, ACCDET_ADC_REG) | ACCDET_EINT_CON_EN);
	if (a->mic_mode == 2) {			/* low cost, no internal bias */
		wr(a, ACCDET_ADC_REG, rd(a, ACCDET_ADC_REG) | 0x08c0);
	} else if (a->mic_mode == 6) {		/* low cost, internal bias */
		wr(a, ACCDET_ADC_REG, rd(a, ACCDET_ADC_REG) | 0x08c0);
		wr(a, ACCDET_MICBIAS_REG, rd(a, ACCDET_MICBIAS_REG) | 0x0104);
	}

	if (a->cur_eint_state == EINT_PIN_PLUG_OUT)
		wr(a, ACCDET_EINT_CTL, rd(a, ACCDET_EINT_CTL) | EINT_IRQ_DE_IN);
	wr(a, ACCDET_EINT_CTL, rd(a, ACCDET_EINT_CTL) | EINT_PWM_THRESH);
	/* disable ACCDET unit, except its clock; arm the EINT */
	a->pre_state_swctrl = rd(a, ACCDET_STATE_SWCTRL);
	wr(a, ACCDET_STATE_SWCTRL, rd(a, ACCDET_STATE_SWCTRL) & ~ACCDET_SWCTRL_EN);
	wr(a, ACCDET_STATE_SWCTRL, rd(a, ACCDET_STATE_SWCTRL) | ACCDET_EINT_PWM_EN);
	wr(a, ACCDET_CTRL, rd(a, ACCDET_CTRL) | ACCDET_EINT_EN);

	wr(a, ACCDET_AUXADC_AUTO_SPL, rd(a, ACCDET_AUXADC_AUTO_SPL) | ACCDET_AUXADC_AUTO_SET);
}

/* ---------------- state machine (vendor check_cable_type) ------------- */

static void check_cable_type(struct accdet *a)
{
	int current_status, n = 0, pre_status;

	current_status = (rd(a, ACCDET_STATE_RG) & 0xc0) >> 6;	/* A=bit1 B=bit0 */
	dev_dbg(a->dev, "accdet irq: [%s] AB=%d\n",
		status_str[a->accdet_status], current_status);
	a->button_status = 0;
	pre_status = a->accdet_status;
	a->irq_clr_flag = false;

	switch (a->accdet_status) {
	case PLUG_OUT:
		if (current_status == 0) {
			mutex_lock(&a->sync_lock);
			if (a->eint_sync) {
				a->cable_type = HEADSET_NO_MIC;
				a->accdet_status = HOOK_SWITCH;
			}
			mutex_unlock(&a->sync_lock);
		} else if (current_status == 1) {
			mutex_lock(&a->sync_lock);
			if (a->eint_sync) {
				a->accdet_status = MIC_BIAS;
				a->cable_type = HEADSET_MIC;
				/* AB=11 debounce=30ms */
				wr(a, ACCDET_DEBOUNCE3, a->s.debounce3 * 30);
			}
			mutex_unlock(&a->sync_lock);
			wr(a, ACCDET_DEBOUNCE0, 0x400);	/* button_press_debounce */
		}
		/* AB=3: no plug-out event in PLUG_OUT (EINT does that) */
		break;

	case MIC_BIAS:
		wr(a, ACCDET_DEBOUNCE0, a->s.debounce0);
		if (current_status == 0) {
			mutex_lock(&a->sync_lock);
			if (a->eint_sync) {
				while ((rd(a, ACCDET_IRQ_STS) & IRQ_STATUS_BIT) && n < 3) {
					n++;
					msleep(20);
				}
				wr(a, ACCDET_IRQ_STS, rd(a, ACCDET_IRQ_STS) & ~IRQ_CLR_BIT);
				a->irq_clr_flag = true;
				a->accdet_status = HOOK_SWITCH;
			}
			mutex_unlock(&a->sync_lock);
			a->button_status = 1;
			mutex_lock(&a->sync_lock);
			if (a->eint_sync)
				multi_key_detection(a, current_status);
			mutex_unlock(&a->sync_lock);
			wr(a, ACCDET_PWM_WIDTH, REGISTER_VALUE(a->s.pwm_width));
			wr(a, ACCDET_PWM_THRESH, REGISTER_VALUE(a->s.pwm_thresh));
		} else if (current_status == 1) {
			mutex_lock(&a->sync_lock);
			if (a->eint_sync) {
				a->accdet_status = MIC_BIAS;
				a->cable_type = HEADSET_MIC;
			}
			mutex_unlock(&a->sync_lock);
		} else if (current_status == 3) {
			mutex_lock(&a->sync_lock);
			if (a->eint_sync)
				a->accdet_status = PLUG_OUT;
			mutex_unlock(&a->sync_lock);
		}
		break;

	case HOOK_SWITCH:
		if (current_status == 1) {
			mutex_lock(&a->sync_lock);
			if (a->eint_sync) {
				multi_key_detection(a, current_status);
				a->accdet_status = MIC_BIAS;
				a->cable_type = HEADSET_MIC;
			}
			mutex_unlock(&a->sync_lock);
			wr(a, ACCDET_DEBOUNCE0, 0x400);
		} else if (current_status == 3) {
			mutex_lock(&a->sync_lock);
			if (a->eint_sync)
				a->accdet_status = PLUG_OUT;
			mutex_unlock(&a->sync_lock);
		}
		/* AB=0: state not changed */
		break;

	default:
		break;
	}

	if (!a->irq_clr_flag) {
		mutex_lock(&a->sync_lock);
		if (a->eint_sync) {
			while ((rd(a, ACCDET_IRQ_STS) & IRQ_STATUS_BIT) && n < 3) {
				n++;
				msleep(20);
			}
		}
		wr(a, ACCDET_IRQ_STS, rd(a, ACCDET_IRQ_STS) & ~IRQ_CLR_BIT);
		mutex_unlock(&a->sync_lock);
		a->irq_clr_flag = true;
	} else {
		a->irq_clr_flag = false;
	}

	dev_dbg(a->dev, "cable type [%s], status [%s] -> [%s]\n",
		report_str[a->cable_type], status_str[pre_status],
		status_str[a->accdet_status]);
}

static void accdet_work_callback(struct work_struct *work)
{
	struct accdet *a = container_of(work, struct accdet, work);

	__pm_stay_awake(a->irq_ws);
	check_cable_type(a);
	mutex_lock(&a->sync_lock);
	if (a->eint_sync)
		report_state(a, a->cable_type);
	mutex_unlock(&a->sync_lock);
	__pm_relax(a->irq_ws);
}

static void disable_micbias_callback(struct work_struct *work)
{
	struct accdet *a = container_of(work, struct accdet, disable_work);

	if (a->cable_type == HEADSET_NO_MIC) {
		/* 3-pole: stop the mic-bias PWM after 6 s */
		wr(a, ACCDET_STATE_SWCTRL,
		   rd(a, ACCDET_STATE_SWCTRL) & ~ACCDET_SWCTRL_IDLE_EN);
		disable_accdet(a);
		dev_dbg(a->dev, "more than 6 s MICBIAS: disabled\n");
	}
}

static void disable_micbias(struct timer_list *t)
{
	struct accdet *a = from_timer(a, t, micbias_timer);

	queue_work(a->disable_wq, &a->disable_work);
}

static void accdet_eint_work_callback(struct work_struct *work)
{
	struct accdet *a = container_of(work, struct accdet, eint_work);

	if (a->cur_eint_state == EINT_PIN_PLUG_IN) {
		dev_dbg(a->dev, "EINT: plug-in\n");
		mutex_lock(&a->sync_lock);
		a->eint_sync = 1;
		mutex_unlock(&a->sync_lock);
		__pm_wakeup_event(a->timer_ws, 7000);
		accdet_init(a);
		wr(a, ACCDET_STATE_SWCTRL,
		   rd(a, ACCDET_STATE_SWCTRL) | ACCDET_SWCTRL_IDLE_EN);
		enable_accdet(a, ACCDET_SWCTRL_EN);
	} else {
		dev_dbg(a->dev, "EINT: plug-out\n");
		mutex_lock(&a->sync_lock);
		a->eint_sync = 0;
		mutex_unlock(&a->sync_lock);
		del_timer_sync(&a->micbias_timer);
		disable_accdet(a);
		headset_plug_out(a);
		wr(a, ACCDET_IRQ_STS, rd(a, ACCDET_IRQ_STS) & ~IRQ_EINT_CLR_BIT);
	}
}

static void accdet_eint_func(struct accdet *a)
{
	if (a->cur_eint_state == EINT_PIN_PLUG_IN) {
		wr(a, ACCDET_EINT_CTL, rd(a, ACCDET_EINT_CTL) & ~(7 << 4));
		wr(a, ACCDET_EINT_CTL, rd(a, ACCDET_EINT_CTL) | EINT_IRQ_DE_IN);
		wr(a, ACCDET_DEBOUNCE3, a->s.debounce3);
		a->cur_eint_state = EINT_PIN_PLUG_OUT;
	} else {
		wr(a, ACCDET_EINT_CTL, rd(a, ACCDET_EINT_CTL) & ~(7 << 4));
		wr(a, ACCDET_EINT_CTL, rd(a, ACCDET_EINT_CTL) | EINT_IRQ_DE_OUT);
		a->cur_eint_state = EINT_PIN_PLUG_IN;
		mod_timer(&a->micbias_timer, jiffies + MICBIAS_DISABLE_TIMER);
	}
	queue_work(a->eint_wq, &a->eint_work);
}

/* vendor accdet_irq_handler(), CONFIG_ACCDET_EINT_IRQ */
static void accdet_irq_handler(struct accdet *a)
{
	u32 sts = rd(a, ACCDET_IRQ_STS);

	if ((sts & IRQ_STATUS_BIT) && !(sts & EINT_IRQ_STATUS_BIT)) {
		clear_accdet_interrupt(a);
		if (a->accdet_status == MIC_BIAS) {
			wr(a, ACCDET_PWM_WIDTH, REGISTER_VALUE(a->s.pwm_width));
			wr(a, ACCDET_PWM_THRESH, REGISTER_VALUE(a->s.pwm_width));
		}
		queue_work(a->wq, &a->work);
		wait_bit_clear(a, ACCDET_IRQ_STS, IRQ_STATUS_BIT);
	} else if (sts & EINT_IRQ_STATUS_BIT) {
		bool to_high = (a->cur_eint_state == EINT_PIN_PLUG_IN) ==
			       a->eint_level_high;

		/* flip the EINT polarity to catch the opposite edge */
		if (to_high)
			wr(a, ACCDET_IRQ_STS, rd(a, ACCDET_IRQ_STS) | EINT_IRQ_POL);
		else
			wr(a, ACCDET_IRQ_STS, rd(a, ACCDET_IRQ_STS) & ~EINT_IRQ_POL);
		clear_accdet_eint_interrupt(a);
		wait_bit_clear(a, ACCDET_IRQ_STS, EINT_IRQ_STATUS_BIT);
		accdet_eint_func(a);
	}
}

/*
 * Replaces the PMIC interrupt: vendor pmic_thread -> pmic_int_handler()
 * calls the INT_STATUS0 bit 12/13 callbacks (both = accdet_irq_handler)
 * and then W1C-clears those bits.
 */
static void accdet_poll(struct work_struct *work)
{
	struct accdet *a = container_of(to_delayed_work(work), struct accdet,
					poll_work);
	u32 sts = rd(a, ACCDET_IRQ_STS);

	if (sts & (IRQ_STATUS_BIT | EINT_IRQ_STATUS_BIT)) {
		u32 ints = rd(a, INT_STATUS_ACCDET) &
			   (RG_ACCDET_IRQ | RG_ACCDET_EINT_IRQ);

		dev_dbg(a->dev, "poll: IRQ_STS %04x INT_STATUS0 %04x\n", sts, ints);
		accdet_irq_handler(a);
		if (ints)
			wr(a, INT_STATUS_ACCDET, ints);	/* W1C our bits only */
	}
	if (!READ_ONCE(a->stopping))
		queue_delayed_work(system_freezable_power_efficient_wq,
				   &a->poll_work,
				   msecs_to_jiffies(max(poll_ms, 10U)));
}

/* ---------------- ALSA jack on the existing card ---------------- */

static int accdet_attach_jack(struct accdet *a)
{
	struct device_node *np;
	struct platform_device *spdev;
	struct snd_soc_card *scard;
	int ret;

	if (!alsa_jack)
		return 0;
	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6797-mt6351-sound");
	if (!np)
		return 0;
	if (!of_device_is_available(np)) {
		of_node_put(np);
		return 0;
	}
	spdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!spdev)
		return -EPROBE_DEFER;
	scard = platform_get_drvdata(spdev);
	if (!spdev->dev.driver || !snd_soc_card_is_instantiated(scard) ||
	    !scard->snd_card) {
		put_device(&spdev->dev);
		return -EPROBE_DEFER;
	}

	ret = snd_jack_new(scard->snd_card, "Headset",
			   SND_JACK_HEADPHONE | SND_JACK_MICROPHONE,
			   &a->jack, false, true /* phantom: no 2nd input dev */);
	if (!ret)
		ret = snd_jack_add_new_kctl(a->jack, "Headphone", SND_JACK_HEADPHONE);
	if (!ret)
		ret = snd_jack_add_new_kctl(a->jack, "Headset Mic", SND_JACK_MICROPHONE);
	if (ret) {
		if (a->jack)
			snd_device_free(scard->snd_card, a->jack);
		a->jack = NULL;
		put_device(&spdev->dev);
		dev_warn(a->dev, "ALSA jack not added: %d\n", ret);
		return 0;
	}
	a->card = scard->snd_card;
	a->sound_dev = &spdev->dev;
	dev_info(a->dev, "jack controls on card '%s'\n", a->card->shortname);
	return 0;
}

static void accdet_detach_jack(struct accdet *a)
{
	if (!a->jack)
		return;
	snd_device_free(a->card, a->jack);
	a->jack = NULL;
	put_device(a->sound_dev);
}

/* ---------------- sysfs ---------------- */

static ssize_t state_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct accdet *a = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", a->cable_type);	/* vendor h2w state */
}
static DEVICE_ATTR_RO(state);

static ssize_t registers_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	static const unsigned int extra[] = {
		0x0246, 0x02a8, INT_CON_ACCDET, INT_STATUS_ACCDET,
		ACCDET_MICBIAS_REG, ACCDET_ADC_REG, ACCDET_AUXADC_AUTO_SPL,
	};
	struct accdet *a = dev_get_drvdata(dev);
	unsigned int r;
	int i, n = 0;

	for (r = ACCDET_RSV; r <= ACCDET_RSV_CON1; r += 2)
		n += sysfs_emit_at(buf, n, "%04x: %04x\n", r, rd(a, r));
	for (i = 0; i < ARRAY_SIZE(extra); i++)
		n += sysfs_emit_at(buf, n, "%04x: %04x\n", extra[i], rd(a, extra[i]));
	n += sysfs_emit_at(buf, n, "status %s cable %s eint %s events %u\n",
			   status_str[a->accdet_status],
			   report_str[a->cable_type],
			   a->cur_eint_state == EINT_PIN_PLUG_IN ? "in" : "out",
			   a->events);
	return n;
}
static DEVICE_ATTR_RO(registers);

static struct attribute *accdet_attrs[] = {
	&dev_attr_state.attr,
	&dev_attr_registers.attr,
	NULL
};
ATTRIBUTE_GROUPS(accdet);

/* ---------------- probe ---------------- */

static void accdet_get_dts_data(struct accdet *a)
{
	/* defaults = vendor aeon6797_6m_n.dts &accdet */
	u32 mode[7] = { 0x500, 0x500, 1, 0x1f0, 0x800, 0x800, 0x20 };
	u32 keys[4] = { 0, 80, 220, 400 };
	struct device_node *np = a->dev->of_node;

	a->mic_mode_vol = 7;
	a->plugout_debounce = 1;
	a->mic_mode = 1;
	if (np) {
		of_property_read_u32_array(np, "headset-mode-setting", mode, 7);
		of_property_read_u32(np, "accdet-mic-vol", &a->mic_mode_vol);
		of_property_read_u32(np, "accdet-plugout-debounce",
				     &a->plugout_debounce);
		of_property_read_u32(np, "accdet-mic-mode", &a->mic_mode);
		of_property_read_u32_array(np, "headset-three-key-threshold",
					   keys, 4);
		a->eint_level_high = of_property_read_bool(np,
						"mediatek,eint-level-high");
	}
	a->s.pwm_width = mode[0];
	a->s.pwm_thresh = mode[1];
	a->s.fall_delay = mode[2];
	a->s.rise_delay = mode[3];
	a->s.debounce0 = mode[4];
	a->s.debounce1 = mode[5];
	a->s.debounce3 = mode[6];
	memcpy(a->three_key, keys + 1, sizeof(a->three_key));
	dev_info(a->dev, "pwm %x/%x deb0 %x deb1 %x deb3 %x mic_vol %u mode %u keys %u/%u/%u%s\n",
		 a->s.pwm_width, a->s.pwm_thresh, a->s.debounce0,
		 a->s.debounce1, a->s.debounce3, a->mic_mode_vol, a->mic_mode,
		 a->three_key[0], a->three_key[1], a->three_key[2],
		 np ? "" : " (built-in vendor defaults, no DT node)");
}

static void accdet_destroy_wqs(void *data)
{
	struct accdet *a = data;

	if (a->eint_wq)
		destroy_workqueue(a->eint_wq);
	if (a->disable_wq)
		destroy_workqueue(a->disable_wq);
	if (a->wq)
		destroy_workqueue(a->wq);
}

static int mt6351_accdet_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct accdet *a;
	int ret;

	a = devm_kzalloc(dev, sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	a->dev = dev;
	a->map = dev_get_regmap(dev->parent, NULL);
	if (!a->map)
		return dev_err_probe(dev, -ENODEV, "no pwrap regmap on parent\n");
	platform_set_drvdata(pdev, a);

	ret = accdet_attach_jack(a);
	if (ret)
		return ret;	/* -EPROBE_DEFER until the sound card is up */

	a->input = devm_input_allocate_device(dev);
	if (!a->input) {
		ret = -ENOMEM;
		goto err_jack;
	}
	a->input->name = "ACCDET";		/* vendor name */
	a->input->phys = "mt6351-accdet/input0";
	a->input->id.bustype = BUS_HOST;
	input_set_capability(a->input, EV_KEY, KEY_PLAYPAUSE);
	input_set_capability(a->input, EV_KEY, KEY_VOLUMEDOWN);
	input_set_capability(a->input, EV_KEY, KEY_VOLUMEUP);
	input_set_capability(a->input, EV_KEY, KEY_VOICECOMMAND);
	input_set_capability(a->input, EV_SW, SW_HEADPHONE_INSERT);
	input_set_capability(a->input, EV_SW, SW_MICROPHONE_INSERT);
	ret = input_register_device(a->input);
	if (ret)
		goto err_jack;

	mutex_init(&a->sync_lock);
	timer_setup(&a->micbias_timer, disable_micbias, 0);
	INIT_WORK(&a->work, accdet_work_callback);
	INIT_WORK(&a->eint_work, accdet_eint_work_callback);
	INIT_WORK(&a->disable_work, disable_micbias_callback);
	INIT_DELAYED_WORK(&a->poll_work, accdet_poll);
	a->wq = alloc_ordered_workqueue("accdet", 0);
	a->eint_wq = alloc_ordered_workqueue("accdet_eint", 0);
	a->disable_wq = alloc_ordered_workqueue("accdet_disable", 0);
	ret = devm_add_action_or_reset(dev, accdet_destroy_wqs, a);
	if (ret)
		goto err_jack;
	if (!a->wq || !a->eint_wq || !a->disable_wq) {
		ret = -ENOMEM;
		goto err_jack;
	}
	a->irq_ws = wakeup_source_register(dev, "accdet irq wakelock");
	a->timer_ws = wakeup_source_register(dev, "accdet timer wakelock");

	/* vendor probe, g_accdet_first == 1 */
	a->first = true;
	a->reported = -1;
	report_state(a, NO_DEVICE);
	a->eint_sync = 1;
	a->cur_eint_state = EINT_PIN_PLUG_OUT;
	accdet_get_dts_data(a);
	accdet_init(a);
	queue_work(a->wq, &a->work);		/* first detection */
	a->first = false;

	queue_delayed_work(system_freezable_power_efficient_wq, &a->poll_work,
			   msecs_to_jiffies(poll_ms));
	dev_info(dev, "ACCDET (PMIC EINT mode) up, polling every %u ms%s\n",
		 poll_ms, a->jack ? ", ALSA jack on" : "");
	return 0;

err_jack:
	accdet_detach_jack(a);
	return ret;
}

static void mt6351_accdet_remove(struct platform_device *pdev)
{
	struct accdet *a = platform_get_drvdata(pdev);

	WRITE_ONCE(a->stopping, true);
	cancel_delayed_work_sync(&a->poll_work);
	del_timer_sync(&a->micbias_timer);
	flush_workqueue(a->eint_wq);
	flush_workqueue(a->wq);
	flush_workqueue(a->disable_wq);
	del_timer_sync(&a->micbias_timer);

	/*
	 * Leave the PMIC quiet: the vendor CONFIG_ACCDET_EINT disable
	 * sequence (IRQ enables off, unit off, clock gated). Only reached on
	 * rmmod; the vendor driver is never removed.
	 */
	wr(a, INT_CON_ACCDET_CLR, RG_ACCDET_IRQ | RG_ACCDET_EINT_IRQ);
	wr(a, ACCDET_STATE_SWCTRL, 0);
	wr(a, ACCDET_CTRL, 0);
	wr(a, TOP_CKPDN_SET, RG_ACCDET_CLK);
	wr(a, INT_STATUS_ACCDET, RG_ACCDET_IRQ | RG_ACCDET_EINT_IRQ);

	report_state(a, NO_DEVICE);
	accdet_detach_jack(a);
	wakeup_source_unregister(a->timer_ws);
	wakeup_source_unregister(a->irq_ws);
}

static int mt6351_accdet_suspend(struct device *dev)
{
	struct accdet *a = dev_get_drvdata(dev);

	/* vendor: nothing (PMIC INT keeps working); we just stop polling */
	cancel_delayed_work_sync(&a->poll_work);
	return 0;
}

static int mt6351_accdet_resume(struct device *dev)
{
	struct accdet *a = dev_get_drvdata(dev);

	queue_delayed_work(system_freezable_power_efficient_wq, &a->poll_work, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(mt6351_accdet_pm, mt6351_accdet_suspend,
				mt6351_accdet_resume);

static const struct of_device_id mt6351_accdet_of_match[] = {
	{ .compatible = "mediatek,mt6351-accdet" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6351_accdet_of_match);

static struct platform_driver mt6351_accdet_driver = {
	.probe = mt6351_accdet_probe,
	.remove_new = mt6351_accdet_remove,
	.driver = {
		.name = "mt6351-accdet",
		.of_match_table = mt6351_accdet_of_match,
		.dev_groups = accdet_groups,
		.pm = pm_sleep_ptr(&mt6351_accdet_pm),
	},
};

/*
 * Without a DT node (the boot image flashed today has none), create the
 * device under pwrap ourselves so "insmod mt6351-accdet.ko" is a complete
 * test. With the DT node from the delta this path is skipped.
 */
static int __init mt6351_accdet_init(void)
{
	struct device_node *np;
	struct platform_device *pwrap;
	int ret;

	ret = platform_driver_register(&mt6351_accdet_driver);
	if (ret)
		return ret;

	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6351-accdet");
	if (np) {
		of_node_put(np);
		return 0;
	}
	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6797-pwrap");
	if (!np)
		goto none;
	pwrap = of_find_device_by_node(np);
	of_node_put(np);
	if (!pwrap)
		goto none;
	self_pdev = platform_device_register_data(&pwrap->dev, "mt6351-accdet",
						  PLATFORM_DEVID_NONE, NULL, 0);
	put_device(&pwrap->dev);
	if (IS_ERR(self_pdev)) {
		ret = PTR_ERR(self_pdev);
		self_pdev = NULL;
		platform_driver_unregister(&mt6351_accdet_driver);
		return ret;
	}
	pr_info("mt6351-accdet: no DT node, instantiated under pwrap\n");
	return 0;
none:
	pr_warn("mt6351-accdet: no DT node and no pwrap device\n");
	return 0;
}

static void __exit mt6351_accdet_exit(void)
{
	if (self_pdev)
		platform_device_unregister(self_pdev);
	platform_driver_unregister(&mt6351_accdet_driver);
}

module_init(mt6351_accdet_init);
module_exit(mt6351_accdet_exit);

MODULE_DESCRIPTION("MT6351 ACCDET headset jack detection (vendor EINT_IRQ mode port)");
MODULE_LICENSE("GPL");
