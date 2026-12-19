// SPDX-License-Identifier: GPL-2.0-only
/*
 * AWINIC AW9120 20-channel LED driver -- Gemini PDA cover/indicator LEDs.
 *
 * Ported from the vendor (Planet/Aeon, Android 3.18) driver
 * drivers/misc/mediatek/aw9120/aw9120_led.c, keeping its hardware
 * sequence and values, replacing its /proc interface with LED class
 * devices (one per output):
 *
 *  - power-up: PDN (GPIO245) low 5 ms, high 5 ms; chip ID (reg 0x00) must
 *    read 0xB223, up to 5 tries 5 ms apart;
 *  - registers are 8-bit address, 16-bit big-endian data, one per
 *    transfer, reads with a repeated start;
 *  - an output is lit exactly like the vendor aw9120_ledN(): GCR.LEDE off,
 *    its IMAX current code, LER enable and CTRS (1 = I2C control) bits,
 *    GCR.LEDE on, then CMDR = 0xBFFF (SETPWMI, all channels, PWM 255);
 *  - brightness 1..3 is the vendor's 3-step level and maps to IMAX code
 *    2/4/6 (vendor tables: level n -> code 2n).
 *
 * Differences from the vendor driver (see docs/geminipda-leds.md):
 *  - no /proc ABI, no SRAM "breath" program;
 *  - all outputs start off (the vendor lit output 20 at probe);
 *  - GCR.LEDE is left off while no output is enabled.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/regmap.h>

#define AW9120_RSTR		0x00	/* read: chip ID */
#define AW9120_GCR		0x01
#define AW9120_GCR_LEDE		BIT(0)
#define AW9120_LER1		0x50	/* outputs 1..12 */
#define AW9120_LER2		0x51	/* outputs 13..20 */
#define AW9120_CTRS1		0x55	/* 1 = I2C control, 0 = SRAM */
#define AW9120_CTRS2		0x56
#define AW9120_IMAX1		0x57	/* 4 outputs per register, 4-bit fields */
#define AW9120_CMDR		0x61
#define AW9120_MAX_REG		0x7f

#define AW9120_CHIP_ID		0xb223
#define AW9120_NUM_OUTPUTS	20
#define AW9120_MAX_LEVEL	3	/* vendor levels 0..3 */
/* vendor: CMDR "LED1~LED20 PWM=0xFF" = SETPWMI, Ch = 0x1f (all), Im = 0xff */
#define AW9120_CMDR_ALL_PWM_MAX	0xbfff

struct aw9120;

struct aw9120_led {
	struct led_classdev cdev;
	struct aw9120 *chip;
	unsigned int out;	/* 1..20 */
};

struct aw9120 {
	struct device *dev;
	struct regmap *regmap;
	struct mutex lock;
	u32 enabled;		/* bit (out - 1) set = output lit */
	struct aw9120_led leds[AW9120_NUM_OUTPUTS];
	unsigned int num_leds;
};

static const struct regmap_config aw9120_regmap_config = {
	.reg_bits = 8,
	.val_bits = 16,
	.max_register = AW9120_MAX_REG,
	.cache_type = REGCACHE_NONE,
};

static int aw9120_set_output(struct aw9120 *chip, unsigned int out,
			     unsigned int level)
{
	unsigned int idx = out - 1;
	unsigned int shift = (idx % 4) * 4;
	unsigned int ler, ctrs, bit;
	u32 enabled;
	int ret;

	if (idx < 12) {
		ler = AW9120_LER1;
		ctrs = AW9120_CTRS1;
		bit = BIT(idx);
	} else {
		ler = AW9120_LER2;
		ctrs = AW9120_CTRS2;
		bit = BIT(idx - 12);
	}

	/* vendor: "GCR-Disable LED Module" before touching IMAX/LER/CTRS */
	ret = regmap_update_bits(chip->regmap, AW9120_GCR, AW9120_GCR_LEDE, 0);
	if (ret)
		return ret;

	ret = regmap_update_bits(chip->regmap, AW9120_IMAX1 + idx / 4,
				 0xf << shift, (level * 2) << shift);
	if (ret)
		return ret;
	ret = regmap_update_bits(chip->regmap, ler, bit, level ? bit : 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(chip->regmap, ctrs, bit, level ? bit : 0);
	if (ret)
		return ret;

	enabled = chip->enabled;
	if (level)
		enabled |= BIT(idx);
	else
		enabled &= ~BIT(idx);
	chip->enabled = enabled;

	if (!enabled)
		return 0;	/* nothing lit: leave the LED module off */

	/* vendor: "GCR-Enable LED Module", then "CMDR-LED1~LED20 PWM=0xFF" */
	ret = regmap_update_bits(chip->regmap, AW9120_GCR, AW9120_GCR_LEDE,
				 AW9120_GCR_LEDE);
	if (ret)
		return ret;
	return regmap_write(chip->regmap, AW9120_CMDR, AW9120_CMDR_ALL_PWM_MAX);
}

static int aw9120_brightness_set(struct led_classdev *cdev,
				 enum led_brightness brightness)
{
	struct aw9120_led *led = container_of(cdev, struct aw9120_led, cdev);
	struct aw9120 *chip = led->chip;
	int ret;

	mutex_lock(&chip->lock);
	ret = aw9120_set_output(chip, led->out, brightness);
	mutex_unlock(&chip->lock);

	return ret;
}

static int aw9120_power_on(struct aw9120 *chip)
{
	struct gpio_desc *pdn;
	unsigned int id = 0;
	int i, ret = -EIO;

	/* vendor aw9120_hw_on(): PDN low 5 ms, high 5 ms */
	pdn = devm_gpiod_get_optional(chip->dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(pdn))
		return dev_err_probe(chip->dev, PTR_ERR(pdn), "enable gpio\n");
	if (pdn) {
		msleep(5);
		gpiod_set_value_cansleep(pdn, 1);
		msleep(5);
	}

	/* vendor: read chip ID up to 5 times, 5 ms apart */
	for (i = 0; i < 5; i++) {
		ret = regmap_read(chip->regmap, AW9120_RSTR, &id);
		if (!ret && id == AW9120_CHIP_ID)
			break;
		msleep(5);
	}
	if (ret)
		return dev_err_probe(chip->dev, ret, "chip ID read failed\n");
	if (id != AW9120_CHIP_ID)
		return dev_err_probe(chip->dev, -ENODEV,
				     "chip ID 0x%04x, expected 0x%04x\n",
				     id, AW9120_CHIP_ID);

	return 0;
}

static int aw9120_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct fwnode_handle *child;
	struct aw9120 *chip;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENODEV;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	chip->dev = dev;
	mutex_init(&chip->lock);

	chip->regmap = devm_regmap_init_i2c(client, &aw9120_regmap_config);
	if (IS_ERR(chip->regmap))
		return dev_err_probe(dev, PTR_ERR(chip->regmap), "regmap\n");

	ret = aw9120_power_on(chip);
	if (ret)
		return ret;

	/* PDN reset leaves everything off; make the known state explicit */
	regmap_update_bits(chip->regmap, AW9120_GCR, AW9120_GCR_LEDE, 0);

	device_for_each_child_node(dev, child) {
		struct led_init_data init_data = {};
		struct aw9120_led *led;
		u32 reg;

		ret = fwnode_property_read_u32(child, "reg", &reg);
		if (ret || reg < 1 || reg > AW9120_NUM_OUTPUTS) {
			dev_err(dev, "%pfw: invalid reg (output 1..20)\n", child);
			fwnode_handle_put(child);
			return -EINVAL;
		}
		if (chip->num_leds >= AW9120_NUM_OUTPUTS) {
			fwnode_handle_put(child);
			return -EINVAL;
		}

		led = &chip->leds[chip->num_leds];
		led->chip = chip;
		led->out = reg;
		led->cdev.max_brightness = AW9120_MAX_LEVEL;
		led->cdev.brightness_set_blocking = aw9120_brightness_set;

		init_data.fwnode = child;
		init_data.devicename = NULL;
		init_data.default_label = ":";

		ret = devm_led_classdev_register_ext(dev, &led->cdev, &init_data);
		if (ret) {
			fwnode_handle_put(child);
			return dev_err_probe(dev, ret, "register output %u\n", reg);
		}
		chip->num_leds++;
	}

	i2c_set_clientdata(client, chip);
	dev_info(dev, "AW9120 (ID 0x%04x), %u outputs\n", AW9120_CHIP_ID,
		 chip->num_leds);
	return 0;
}

static const struct of_device_id aw9120_of_match[] = {
	{ .compatible = "awinic,aw9120" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw9120_of_match);

static const struct i2c_device_id aw9120_id[] = {
	{ "aw9120" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, aw9120_id);

static struct i2c_driver aw9120_driver = {
	.driver = {
		.name = "leds-aw9120",
		.of_match_table = aw9120_of_match,
	},
	.probe = aw9120_probe,
	.id_table = aw9120_id,
};
module_i2c_driver(aw9120_driver);

MODULE_DESCRIPTION("AWINIC AW9120 LED driver (Gemini PDA indicator LEDs)");
MODULE_LICENSE("GPL");
