// SPDX-License-Identifier: GPL-2.0
//
// mt6351-vibr-test — module-only test of the Gemini PDA vibrator on the
// CURRENTLY FLASHED kernel (no DTB/boot image change needed).
//
// The real integration (docs/geminipda-vibrator.md) is:
//   - delta mt6351-regulator.c gains the VIBR LDO (built-in),
//   - the DTS gets the vibr regulator node + a "regulator-haptic" node,
//   - CONFIG_INPUT_REGULATOR_HAPTIC / CONFIG_INPUT_FF_MEMLESS = y.
// That needs a reflash. This module reproduces the same thing at runtime
// so the motor can be tried first:
//   1. registers the VIBR LDO on the pwrap regmap with exactly the same
//      regulator_desc as the delta driver (table, VOSEL [10:8] of
//      0x0AE6, EN = bit 1 of 0x0A3A) and the same constraints as the DTS
//      node (2.8 V fixed + applied at registration, 44 us enable delay),
//   2. registers a "regulator-haptic" platform device with
//      min = max = 2.8 V platform data and maps its "haptic" supply to
//      this regulator.
// regulator-haptic.ko + ff-memless.ko (unmodified mainline sources,
// built alongside) then bind and expose the input FF device.
//
// Load order: ff-memless, regulator-haptic, mt6351-vibr-test.
// Unload in reverse (rmmod regulator_haptic first releases the supply).

#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_data/regulator-haptic.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>

#define MT6351_LDO_VIBR_CON0		0x0a3a	/* RG_VIBR_EN = bit 1 */
#define MT6351_VIBR_ANA_CON0		0x0ae6	/* RG_VIBR_VOSEL = [10:8] */
#define MT6351_LDO_EN			BIT(1)
#define MT6351_VIBR_VOSEL_MASK		GENMASK(10, 8)

#define VIBR_UV				2800000	/* vendor vib_vol = 5 */

static const unsigned int mt6351_vibr_voltages[] = {
	1200000, 1300000, 1500000, 1800000,
	2000000, 2800000, 3000000, 3300000,
};

static const struct regulator_ops mt6351_ldo_table_ops = {
	.list_voltage = regulator_list_voltage_table,
	.map_voltage = regulator_map_voltage_ascend,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
};

static const struct regulator_desc vibr_desc = {
	.name = "vibr",
	.ops = &mt6351_ldo_table_ops,
	.type = REGULATOR_VOLTAGE,
	.id = 0,
	.owner = THIS_MODULE,
	.n_voltages = ARRAY_SIZE(mt6351_vibr_voltages),
	.volt_table = mt6351_vibr_voltages,
	.vsel_reg = MT6351_VIBR_ANA_CON0,
	.vsel_mask = MT6351_VIBR_VOSEL_MASK,
	.enable_reg = MT6351_LDO_VIBR_CON0,
	.enable_mask = MT6351_LDO_EN,
};

static struct regulator_consumer_supply vibr_consumers[] = {
	REGULATOR_SUPPLY("haptic", "regulator-haptic"),
};

/* Same as the DTS vibr node: 2.8 V fixed (apply_uV), 44 us enable */
static struct regulator_init_data vibr_init_data = {
	.constraints = {
		.name = "vibr",
		.min_uV = VIBR_UV,
		.max_uV = VIBR_UV,
		.apply_uV = true,
		.valid_ops_mask = REGULATOR_CHANGE_STATUS,
		.enable_time = 44,
	},
	.num_consumer_supplies = ARRAY_SIZE(vibr_consumers),
	.consumer_supplies = vibr_consumers,
};

static const struct regulator_haptic_data haptic_pdata = {
	.max_volt = VIBR_UV,
	.min_volt = VIBR_UV,
};

static struct platform_device *reg_pdev;
static struct platform_device *haptic_pdev;
static struct regulator_dev *vibr_rdev;

static int __init mt6351_vibr_test_init(void)
{
	struct device_node *np;
	struct platform_device *pwrap;
	struct regulator_config cfg = {};
	struct regmap *regmap;
	unsigned int con0 = 0, ana0 = 0;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6797-pwrap");
	if (!np)
		return -ENODEV;
	pwrap = of_find_device_by_node(np);
	of_node_put(np);
	if (!pwrap)
		return -EPROBE_DEFER;
	regmap = dev_get_regmap(&pwrap->dev, NULL);
	if (!regmap) {
		put_device(&pwrap->dev);
		return -ENODEV;
	}

	regmap_read(regmap, MT6351_LDO_VIBR_CON0, &con0);
	regmap_read(regmap, MT6351_VIBR_ANA_CON0, &ana0);
	pr_info("mt6351-vibr-test: before: VIBR_CON0=0x%04x VIBR_ANA_CON0=0x%04x (VOSEL=%lu)\n",
		con0, ana0, (ana0 & MT6351_VIBR_VOSEL_MASK) >> 8);

	reg_pdev = platform_device_register_simple("mt6351-vibr-test", -1,
						   NULL, 0);
	if (IS_ERR(reg_pdev)) {
		ret = PTR_ERR(reg_pdev);
		goto err_put;
	}

	cfg.dev = &reg_pdev->dev;
	cfg.regmap = regmap;
	cfg.init_data = &vibr_init_data;
	vibr_rdev = regulator_register(&reg_pdev->dev, &vibr_desc, &cfg);
	if (IS_ERR(vibr_rdev)) {
		ret = PTR_ERR(vibr_rdev);
		pr_err("mt6351-vibr-test: regulator_register: %d\n", ret);
		goto err_pdev;
	}

	regmap_read(regmap, MT6351_LDO_VIBR_CON0, &con0);
	regmap_read(regmap, MT6351_VIBR_ANA_CON0, &ana0);
	pr_info("mt6351-vibr-test: vibr registered: VIBR_CON0=0x%04x VIBR_ANA_CON0=0x%04x (VOSEL=%lu)\n",
		con0, ana0, (ana0 & MT6351_VIBR_VOSEL_MASK) >> 8);

	haptic_pdev = platform_device_register_data(NULL, "regulator-haptic",
						    PLATFORM_DEVID_NONE,
						    &haptic_pdata,
						    sizeof(haptic_pdata));
	if (IS_ERR(haptic_pdev)) {
		ret = PTR_ERR(haptic_pdev);
		goto err_reg;
	}

	put_device(&pwrap->dev);
	return 0;

err_reg:
	regulator_unregister(vibr_rdev);
err_pdev:
	platform_device_unregister(reg_pdev);
err_put:
	put_device(&pwrap->dev);
	return ret;
}

static void __exit mt6351_vibr_test_exit(void)
{
	/* unbinds regulator-haptic (its remove/close turns VIBR off) */
	platform_device_unregister(haptic_pdev);
	regulator_unregister(vibr_rdev);
	platform_device_unregister(reg_pdev);
}

module_init(mt6351_vibr_test_init);
module_exit(mt6351_vibr_test_exit);

MODULE_DESCRIPTION("Gemini PDA: MT6351 VIBR LDO + regulator-haptic test (module-only)");
MODULE_LICENSE("GPL");
