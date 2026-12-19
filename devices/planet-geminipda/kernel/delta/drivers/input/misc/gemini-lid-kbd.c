// SPDX-License-Identifier: GPL-2.0
/*
 * Gemini PDA: no keyboard input while the lid is shut.
 *
 * When the clamshell closes, the display presses on the keyboard: on the
 * unit, SW_LID=1 arrives first and ~80 ms later a dozen keys go down (and
 * auto-repeat) for as long as the lid stays shut. Those reached userspace
 * and were typed into whatever had focus during the few seconds before the
 * system suspended.
 *
 * The vendor kernel (gemini-linux-kernel-3.18,
 * drivers/misc/mediatek/aw9523/aw9523_key.c) handles it in the keyboard
 * driver: on HALL_FCOVER_CLOSE it sets is_device_closed, disables the
 * AW9523 interrupt and reports no keys until the lid opens again ("to avoid
 * reporting random keys during suspend/resume").
 *
 * Here the keyboard (matrix keypad on the AW9523B GPIO expander, input
 * device "keyboard") and the lid (gpio-keys "lid-switch") are separate
 * drivers, so the same rule is an input filter between them:
 *  - while SW_LID is 1, key presses and repeats from the keyboard are
 *    dropped, and so is the later release of a key whose press was dropped;
 *  - the release of a key that went down before the lid closed is passed,
 *    so nothing stays stuck down;
 *  - the lid state is read at connect, so loading late is fine.
 */
#include <linux/bitmap.h>
#include <linux/input.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

static char *kbd_name = "keyboard";
module_param(kbd_name, charp, 0444);
MODULE_PARM_DESC(kbd_name, "input device name of the internal keyboard");

static bool enable = true;
module_param(enable, bool, 0644);
MODULE_PARM_DESC(enable, "drop keyboard input while the lid is shut");

static unsigned long stat_dropped;
module_param(stat_dropped, ulong, 0444);
MODULE_PARM_DESC(stat_dropped, "key events dropped while the lid was shut");

static DEFINE_SPINLOCK(lk_lock);
static bool lid_closed;
static DECLARE_BITMAP(swallowed, KEY_CNT);	/* presses we dropped */

static bool lk_filter(struct input_handle *handle, unsigned int type,
		      unsigned int code, int value)
{
	unsigned long flags;
	bool drop = false;

	if (handle->private) {			/* the lid switch */
		if (type == EV_SW && code == SW_LID) {
			spin_lock_irqsave(&lk_lock, flags);
			lid_closed = value;
			spin_unlock_irqrestore(&lk_lock, flags);
		}
		return false;
	}

	/* the keyboard */
	if (type != EV_KEY || code >= KEY_CNT)
		return false;
	spin_lock_irqsave(&lk_lock, flags);
	if (value == 0) {
		/* release: drop only if its press was dropped */
		drop = __test_and_clear_bit(code, swallowed);
	} else if (lid_closed && READ_ONCE(enable)) {
		if (value == 1)
			__set_bit(code, swallowed);
		drop = test_bit(code, swallowed);
	} else if (value == 2) {
		drop = test_bit(code, swallowed);	/* repeat of a dropped press */
	}
	spin_unlock_irqrestore(&lk_lock, flags);
	if (drop)
		stat_dropped++;
	return drop;
}

static bool lk_match(struct input_handler *handler, struct input_dev *dev)
{
	if (test_bit(EV_SW, dev->evbit) && test_bit(SW_LID, dev->swbit))
		return true;
	return dev->name && !strcmp(dev->name, kbd_name) &&
	       test_bit(EV_KEY, dev->evbit);
}

static int lk_connect(struct input_handler *handler, struct input_dev *dev,
		      const struct input_device_id *id)
{
	struct input_handle *handle;
	bool is_lid = test_bit(EV_SW, dev->evbit) && test_bit(SW_LID, dev->swbit);
	unsigned long flags;
	int ret;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;
	handle->dev = dev;
	handle->handler = handler;
	handle->name = "gemini-lid-kbd";
	handle->private = is_lid ? (void *)1 : NULL;

	ret = input_register_handle(handle);
	if (ret)
		goto err_free;
	ret = input_open_device(handle);
	if (ret)
		goto err_unregister;

	if (is_lid) {
		spin_lock_irqsave(&lk_lock, flags);
		lid_closed = test_bit(SW_LID, dev->sw);
		spin_unlock_irqrestore(&lk_lock, flags);
	}
	pr_info("gemini-lid-kbd: %s \"%s\"%s\n", is_lid ? "lid" : "keyboard",
		dev->name, is_lid ? (lid_closed ? " (closed)" : " (open)") : "");
	return 0;

err_unregister:
	input_unregister_handle(handle);
err_free:
	kfree(handle);
	return ret;
}

static void lk_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id lk_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_SWBIT,
		.evbit = { BIT_MASK(EV_SW) },
		.swbit = { [BIT_WORD(SW_LID)] = BIT_MASK(SW_LID) },
	},
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_KEY) },
	},
	{ }
};
MODULE_DEVICE_TABLE(input, lk_ids);

static struct input_handler lk_handler = {
	.filter		= lk_filter,
	.match		= lk_match,
	.connect	= lk_connect,
	.disconnect	= lk_disconnect,
	.name		= "gemini-lid-kbd",
	.id_table	= lk_ids,
};

static int __init lk_init(void)
{
	return input_register_handler(&lk_handler);
}

static void __exit lk_exit(void)
{
	input_unregister_handler(&lk_handler);
}

module_init(lk_init);
module_exit(lk_exit);
MODULE_DESCRIPTION("Gemini PDA: drop keyboard input while the lid is shut (vendor aw9523 hall rule)");
MODULE_LICENSE("GPL");
