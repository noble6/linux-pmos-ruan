// SPDX-License-Identifier: GPL-2.0-only
/*
 * SY7758 / SGM37604A LED backlight drivers on the Redmi Pad Pro 5G.
 *
 * The tablet has two of them, one per I2C bus, driving half the LED
 * strings each. The node without "sy,secondary" registers the backlight
 * device and drives every chip found. Register 0x03 tells the parts
 * apart: 0x63 is the SY7758, 0x30 the SGM37604A.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>

#define SY7758_REG_ID		0x03
#define SY7758_ID		0x63
#define SGM37604A_ID		0x30

/* Panel levels above this saturate the LEDs; scale as the stock BOE table */
#define SY7758_MAX_LEVEL	0x9e8

struct sy7758 {
	struct list_head entry;
	struct regmap *regmap;
	struct device *dev;
	bool is_sy7758;
	bool on;
};

/* I2C-only brightness, as upstream sy7758 */
#define SY7758_MODE_I2C	0x85

static LIST_HEAD(sy7758_list);
static DEFINE_MUTEX(sy7758_lock);

static const struct regmap_config sy7758_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xff,
};

static void sy7758_write(struct sy7758 *sy, u8 reg, u8 val)
{
	int ret = regmap_write(sy->regmap, reg, val);

	if (ret)
		dev_err(sy->dev, "write 0x%02x = 0x%02x failed: %d\n", reg, val, ret);
}

static void sy7758_set_level(struct sy7758 *sy, u32 lvl)
{
	if (sy->is_sy7758) {
		sy7758_write(sy, 0x10, lvl & 0xff);
		sy7758_write(sy, 0x11, lvl >> 8);
	} else {
		sy7758_write(sy, 0x1a, lvl & 0xf);
		sy7758_write(sy, 0x19, lvl >> 4);
	}
}

static bool sy7758_is_enabled(struct sy7758 *sy)
{
	unsigned int val = 0;

	if (regmap_read(sy->regmap, sy->is_sy7758 ? 0x01 : 0x1b, &val))
		return false;
	return sy->is_sy7758 ? val == SY7758_MODE_I2C : val == 0x01;
}

static void sy7758_enable(struct sy7758 *sy, u32 lvl)
{
	if (sy->is_sy7758) {
		sy7758_write(sy, 0x01, SY7758_MODE_I2C);
		sy7758_write(sy, 0xa2, 0x20);
		sy7758_write(sy, 0xa1, 0xef);
		sy7758_write(sy, 0x16, 0x0f);
		sy7758_set_level(sy, lvl);
		sy7758_write(sy, 0xa4, 0x02);
		sy7758_write(sy, 0xa2, 0x28);
	} else {
		sy7758_write(sy, 0x11, 0x65);
		sy7758_write(sy, 0x1b, 0x01);
		sy7758_set_level(sy, lvl);
	}
	sy->on = true;
}

static int sy7758_update_status(struct backlight_device *bl)
{
	u32 level = backlight_get_brightness(bl);
	u32 lvl = level * 1507 / 1000;
	struct sy7758 *sy;

	mutex_lock(&sy7758_lock);
	list_for_each_entry(sy, &sy7758_list, entry) {
		if (!lvl) {
			sy7758_set_level(sy, 0);
			sy->on = false;
		} else if (!sy->on || !sy7758_is_enabled(sy)) {
			sy7758_enable(sy, lvl);
		} else {
			sy7758_set_level(sy, lvl);
		}
	}
	mutex_unlock(&sy7758_lock);

	return 0;
}

static const struct backlight_ops sy7758_bl_ops = {
	.options = BL_CORE_SUSPENDRESUME,
	.update_status = sy7758_update_status,
};

static int sy7758_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = SY7758_MAX_LEVEL,
		.brightness = SY7758_MAX_LEVEL / 2,
		.scale = BACKLIGHT_SCALE_LINEAR,
	};
	struct backlight_device *bl;
	struct sy7758 *sy;
	unsigned int id = 0;
	int ret;

	sy = devm_kzalloc(dev, sizeof(*sy), GFP_KERNEL);
	if (!sy)
		return -ENOMEM;

	sy->dev = dev;
	sy->regmap = devm_regmap_init_i2c(i2c, &sy7758_regmap_config);
	if (IS_ERR(sy->regmap))
		return PTR_ERR(sy->regmap);

	ret = regmap_read(sy->regmap, SY7758_REG_ID, &id);
	if (ret)
		return dev_err_probe(dev, ret, "no chip at 0x%02x\n", i2c->addr);

	sy->is_sy7758 = id == SY7758_ID;
	if (!sy->is_sy7758 && id != SGM37604A_ID)
		dev_warn(dev, "unknown id 0x%02x, treating as SGM37604A\n", id);

	/* The bootloader leaves the backlight on */
	sy->on = true;

	mutex_lock(&sy7758_lock);
	list_add_tail(&sy->entry, &sy7758_list);
	mutex_unlock(&sy7758_lock);

	dev_info(dev, "%s backlight\n", sy->is_sy7758 ? "SY7758" : "SGM37604A");

	if (of_property_read_bool(dev->of_node, "sy,secondary"))
		return 0;

	bl = devm_backlight_device_register(dev, "backlight", dev, sy,
					    &sy7758_bl_ops, &props);
	if (IS_ERR(bl))
		return PTR_ERR(bl);

	i2c_set_clientdata(i2c, bl);
	return 0;
}

static void sy7758_remove(struct i2c_client *i2c)
{
	struct sy7758 *sy, *tmp;

	mutex_lock(&sy7758_lock);
	list_for_each_entry_safe(sy, tmp, &sy7758_list, entry)
		if (sy->dev == &i2c->dev)
			list_del(&sy->entry);
	mutex_unlock(&sy7758_lock);
}

static const struct of_device_id sy7758_of_match[] = {
	{ .compatible = "sy,sy7758" },
	{ }
};
MODULE_DEVICE_TABLE(of, sy7758_of_match);

static struct i2c_driver sy7758_driver = {
	.driver = {
		.name = "sy7758-dual",
		.of_match_table = sy7758_of_match,
	},
	.probe = sy7758_probe,
	.remove = sy7758_remove,
};
module_i2c_driver(sy7758_driver);

MODULE_DESCRIPTION("SY7758 / SGM37604A backlight driver");
MODULE_LICENSE("GPL");
