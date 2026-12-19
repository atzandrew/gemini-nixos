// SPDX-License-Identifier: GPL-2.0-only
/*
 * MT6351 PMIC ISINK indicator LEDs (Gemini PDA "red" / "green").
 *
 * The vendor (Android 3.18) DTS declares led0 "red" and led1 "green" with
 * led_mode 3 (MT65XX_LED_MODE_PMIC), data 1 / 2 (= NLED_ISINK0 / ISINK1).
 * This driver repeats the vendor drivers/misc/mediatek/leds/mt6797/leds.c
 * register sequence on the pwrap regmap:
 *
 *  mt_brightness_set_pmic():  DRV_32K_CK_PDN = 0, ISINKn_CK_PDN = 0,
 *    ISINKn_CK_CKSEL = 0 (32 kHz), CHn_MODE = PWM, CHn_STEP = 0 (4 mA),
 *    DIMn_DUTY = 15, DIMn_FSEL = 0 (1 kHz), CHn_EN = level ? 1 : 0
 *  mt_led_blink_pmic():  the same with DIMn_DUTY = 32 * on / (on + off)
 *    and DIMn_FSEL from the blink period (32 kHz clock, vendor
 *    ISINK_FSEL enum: period = (FSEL + 1) ms), CHn_EN = 1
 *
 * Like the vendor driver, the LEDs are on/off (max_brightness 1) and the
 * block clocks are not gated again when a LED goes off.
 *
 * The node sits directly under the pwrap node and uses the pwrap regmap
 * (same pattern as mt6351-keys / mt6351-rtc / mt6351-regulator here).
 */

#include <linux/bitfield.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>

/* MT6351 registers (vendor mach/upmu_hw.h) */
#define MT6351_TOP_CKPDN_CON0		0x023a
#define  MT6351_DRV_32K_CK_PDN		BIT(3)
#define  MT6351_DRV_ISINK_CK_PDN(n)	BIT(4 + (n))	/* n = 0, 1 */
#define MT6351_TOP_CKSEL_CON0		0x025e
#define  MT6351_DRV_ISINK_CK_CKSEL(n)	BIT(2 + (n))
#define MT6351_ISINK_CON0(n)		(0x0810 + (n) * 8)	/* DIM_FSEL[15:0] */
#define MT6351_ISINK_CON1(n)		(0x0812 + (n) * 8)
#define  MT6351_ISINK_STEP_MASK		GENMASK(14, 12)
#define  MT6351_ISINK_DUTY_MASK		GENMASK(11, 7)
#define MT6351_ISINK_EN_CTRL		0x0836
#define  MT6351_ISINK_CH_EN(n)		BIT(n)
#define MT6351_ISINK_MODE_CTRL		0x0838
#define  MT6351_ISINK_CH_MODE_MASK(n)	(0x3 << (14 - 2 * (n)))

#define MT6351_ISINK_MODE_PWM		0
#define MT6351_ISINK_STEP_4MA		0	/* vendor ISINK_0 */
#define MT6351_ISINK_DUTY_ON		15	/* vendor steady-on duty */
#define MT6351_ISINK_FSEL_1KHZ		0	/* vendor ISINK_1KHZ */
#define MT6351_NUM_ISINK		2

struct mt6351_leds;

struct mt6351_led {
	struct led_classdev cdev;
	struct mt6351_leds *chip;
	unsigned int ch;	/* 0 = ISINK0, 1 = ISINK1 */
};

struct mt6351_leds {
	struct device *dev;
	struct regmap *regmap;
	struct mutex lock;
	struct mt6351_led leds[MT6351_NUM_ISINK];
};

/* vendor mt_brightness_set_pmic() / mt_led_blink_pmic() body */
static int mt6351_isink_config(struct mt6351_leds *chip, unsigned int ch,
			       unsigned int duty, unsigned int fsel, bool on)
{
	struct regmap *map = chip->regmap;
	int ret;

	ret = regmap_update_bits(map, MT6351_TOP_CKPDN_CON0,
				 MT6351_DRV_32K_CK_PDN, 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6351_TOP_CKPDN_CON0,
				 MT6351_DRV_ISINK_CK_PDN(ch), 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6351_TOP_CKSEL_CON0,
				 MT6351_DRV_ISINK_CK_CKSEL(ch), 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6351_ISINK_MODE_CTRL,
				 MT6351_ISINK_CH_MODE_MASK(ch),
				 MT6351_ISINK_MODE_PWM);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6351_ISINK_CON1(ch),
				 MT6351_ISINK_STEP_MASK | MT6351_ISINK_DUTY_MASK,
				 FIELD_PREP(MT6351_ISINK_STEP_MASK,
					    MT6351_ISINK_STEP_4MA) |
				 FIELD_PREP(MT6351_ISINK_DUTY_MASK, duty));
	if (ret)
		return ret;
	ret = regmap_write(map, MT6351_ISINK_CON0(ch), fsel);
	if (ret)
		return ret;
	return regmap_update_bits(map, MT6351_ISINK_EN_CTRL,
				  MT6351_ISINK_CH_EN(ch),
				  on ? MT6351_ISINK_CH_EN(ch) : 0);
}

static int mt6351_led_set(struct led_classdev *cdev,
			  enum led_brightness brightness)
{
	struct mt6351_led *led = container_of(cdev, struct mt6351_led, cdev);
	struct mt6351_leds *chip = led->chip;
	int ret;

	mutex_lock(&chip->lock);
	ret = mt6351_isink_config(chip, led->ch, MT6351_ISINK_DUTY_ON,
				  MT6351_ISINK_FSEL_1KHZ, brightness != LED_OFF);
	mutex_unlock(&chip->lock);

	return ret;
}

static int mt6351_led_blink(struct led_classdev *cdev,
			    unsigned long *delay_on, unsigned long *delay_off)
{
	struct mt6351_led *led = container_of(cdev, struct mt6351_led, cdev);
	struct mt6351_leds *chip = led->chip;
	unsigned long period;
	unsigned int duty;
	int ret;

	if (!*delay_on && !*delay_off) {
		*delay_on = 500;
		*delay_off = 500;
	}

	period = *delay_on + *delay_off;
	period = clamp(period, 1UL, 65536UL);
	duty = 32 * *delay_on / (*delay_on + *delay_off);	/* vendor formula */
	duty = clamp(duty, 1U, 31U);

	/* report back what the hardware will do */
	*delay_on = DIV_ROUND_CLOSEST(period * duty, 32);
	*delay_off = period - *delay_on;

	mutex_lock(&chip->lock);
	ret = mt6351_isink_config(chip, led->ch, duty, period - 1, true);
	mutex_unlock(&chip->lock);

	return ret;
}

static int mt6351_leds_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct fwnode_handle *child;
	struct mt6351_leds *chip;
	unsigned int en;
	int ret;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	chip->dev = dev;
	mutex_init(&chip->lock);

	chip->regmap = dev_get_regmap(dev->parent, NULL);
	if (!chip->regmap)
		return dev_err_probe(dev, -ENODEV, "no pwrap regmap on parent\n");

	ret = regmap_read(chip->regmap, MT6351_ISINK_EN_CTRL, &en);
	if (ret)
		return dev_err_probe(dev, ret, "ISINK_EN_CTRL read\n");
	dev_info(dev, "ISINK_EN_CTRL 0x%04x at probe\n", en);

	device_for_each_child_node(dev, child) {
		struct led_init_data init_data = {};
		struct mt6351_led *led;
		u32 reg;

		ret = fwnode_property_read_u32(child, "reg", &reg);
		if (ret || reg >= MT6351_NUM_ISINK || chip->leds[reg].chip) {
			dev_err(dev, "%pfw: invalid reg (ISINK 0 or 1)\n", child);
			fwnode_handle_put(child);
			return -EINVAL;
		}

		led = &chip->leds[reg];
		led->chip = chip;
		led->ch = reg;
		led->cdev.max_brightness = 1;
		led->cdev.brightness_set_blocking = mt6351_led_set;
		led->cdev.blink_set = mt6351_led_blink;

		/*
		 * Start off, like the vendor's first mt_brightness_set_pmic()
		 * call that clears the other ISINK enables.
		 */
		mutex_lock(&chip->lock);
		ret = regmap_update_bits(chip->regmap, MT6351_ISINK_EN_CTRL,
					 MT6351_ISINK_CH_EN(reg), 0);
		mutex_unlock(&chip->lock);
		if (ret) {
			fwnode_handle_put(child);
			return ret;
		}

		init_data.fwnode = child;
		init_data.default_label = ":";
		ret = devm_led_classdev_register_ext(dev, &led->cdev, &init_data);
		if (ret) {
			fwnode_handle_put(child);
			return dev_err_probe(dev, ret, "register ISINK%u\n", reg);
		}
	}

	return 0;
}

static const struct of_device_id mt6351_leds_of_match[] = {
	{ .compatible = "mediatek,mt6351-leds" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6351_leds_of_match);

static struct platform_driver mt6351_leds_driver = {
	.driver = {
		.name = "leds-mt6351",
		.of_match_table = mt6351_leds_of_match,
	},
	.probe = mt6351_leds_probe,
};
module_platform_driver(mt6351_leds_driver);

MODULE_DESCRIPTION("MT6351 PMIC ISINK LED driver (Gemini PDA)");
MODULE_LICENSE("GPL");
