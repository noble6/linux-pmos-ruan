// SPDX-License-Identifier: GPL-2.0-only
/*
 * SI-IN SIA81xx (SIA8159, SIA8159A, SIA815T) analog input class-D amplifier.
 *
 * The amplifier takes an analog input and is configured over I2C. The
 * register settings for each chip variant come from the vendor parameter
 * file (sipa.bin): a start-up list written when the amplifier is powered
 * and a shut-down list written before it is powered off.
 */

#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>

#define SIA81XX_REG_ID		0x00
#define SIA81XX_MAX_REG		0xff

/* sipa.bin layout */
#define SIPA_SCENES		6
#define SIPA_CHANNELS		4
#define SIPA_HDR_SIZE		(8 + SIPA_CHANNELS * (4 + 12 + 28) + 4)
#define SIPA_CHIP_CFG_SIZE	192
#define SIPA_REG_PROC_SIZE	(20 + 4 * SIPA_SCENES)
#define SIPA_ACT_READ		0
#define SIPA_ACT_WRITE		1
#define SIPA_ACT_CHECK		2
#define SIPA_ACT_PAD		3

/* chip types used in sipa.bin */
#define SIPA_TYPE_SIA8159	4
#define SIPA_TYPE_SIA8159A	5
#define SIPA_TYPE_SIA815T	18

struct sia81xx {
	struct device *dev;
	struct regmap *regmap;
	struct gpio_desc *reset;
	struct mutex lock;
	const struct firmware *fw;
	const char *fw_name;
	u32 channel;
	unsigned int chip_id;
	int type;
	struct delayed_work on_work;
	bool wanted;
	bool powered;
};

struct sipa_list {
	u32 offset;
	u32 num;
	u32 size;
};

static const struct regmap_config sia81xx_regmap = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = SIA81XX_MAX_REG,
	.cache_type = REGCACHE_NONE,
};

static int sia81xx_type_from_id(unsigned int id)
{
	if (id >= 0x60 && id <= 0x68)
		return SIPA_TYPE_SIA8159;
	if (id == 0x58)
		return SIPA_TYPE_SIA8159A;
	if (id >= 0x6a && id <= 0x6f)
		return SIPA_TYPE_SIA815T;
	return -ENODEV;
}

static const char *sia81xx_type_name(int type)
{
	switch (type) {
	case SIPA_TYPE_SIA8159:
		return "SIA8159";
	case SIPA_TYPE_SIA8159A:
		return "SIA8159A";
	case SIPA_TYPE_SIA815T:
		return "SIA815T";
	}
	return "unknown";
}

static u32 rd32(const u8 *p)
{
	return get_unaligned_le32(p);
}

static void sipa_read_list(const u8 *p, struct sipa_list *l)
{
	l->offset = rd32(p);
	l->num = rd32(p + 4);
	l->size = rd32(p + 8);
}

/* Find this channel's chip config for the detected chip type. */
static const u8 *sia81xx_chip_cfg(struct sia81xx *sia, const u8 **data,
				  size_t *data_len)
{
	const struct firmware *fw = sia->fw;
	struct sipa_list cfgs;
	const u8 *d;
	size_t len;
	u32 i;

	if (fw->size < SIPA_HDR_SIZE)
		return NULL;
	if (rd32(fw->data + 8 + 4 * sia->channel) != 1)
		return NULL;

	sipa_read_list(fw->data + 8 + 4 * SIPA_CHANNELS + 12 * sia->channel, &cfgs);
	d = fw->data + SIPA_HDR_SIZE;
	len = fw->size - SIPA_HDR_SIZE;
	if (cfgs.size != SIPA_CHIP_CFG_SIZE ||
	    cfgs.offset + (u64)cfgs.num * cfgs.size > len)
		return NULL;

	for (i = 0; i < cfgs.num; i++) {
		const u8 *c = d + cfgs.offset + i * cfgs.size;

		if (rd32(c) == sia->type) {
			*data = d;
			*data_len = len;
			return c;
		}
	}
	return NULL;
}

static int sia81xx_run_list(struct sia81xx *sia, const u8 *list_desc,
			    const u8 *data, size_t data_len)
{
	struct sipa_list l;
	unsigned int val;
	u32 i;
	int ret;

	sipa_read_list(list_desc, &l);
	if (!l.num)
		return 0;
	if (l.size != SIPA_REG_PROC_SIZE ||
	    l.offset + (u64)l.num * l.size > data_len)
		return -EINVAL;

	for (i = 0; i < l.num; i++) {
		const u8 *r = data + l.offset + i * l.size;
		u32 addr = rd32(r), mask = rd32(r + 4), act = rd32(r + 8);
		u32 delay = rd32(r + 16), v = rd32(r + 20); /* playback scene */

		if (addr > SIA81XX_MAX_REG)
			return -EINVAL;

		switch (act) {
		case SIPA_ACT_WRITE:
			if ((mask & 0xff) == 0xff)
				ret = regmap_write(sia->regmap, addr, v & 0xff);
			else
				ret = regmap_update_bits(sia->regmap, addr, mask, v);
			break;
		case SIPA_ACT_CHECK:
			ret = regmap_read(sia->regmap, addr, &val);
			if (!ret && (val & mask) != (v & mask)) {
				dev_err(sia->dev, "reg 0x%02x = 0x%02x, expected 0x%02x\n",
					addr, val, v & mask);
				ret = -EIO;
			}
			break;
		case SIPA_ACT_READ:
		case SIPA_ACT_PAD:
			ret = 0;
			break;
		default:
			ret = -EINVAL;
		}
		if (ret)
			return ret;
		if (delay)
			fsleep(delay);
	}
	return 0;
}

static int sia81xx_load_fw(struct sia81xx *sia)
{
	int ret;

	if (sia->fw)
		return 0;
	ret = request_firmware(&sia->fw, sia->fw_name, sia->dev);
	if (ret)
		dev_err(sia->dev, "failed to load %s: %d\n", sia->fw_name, ret);
	return ret;
}

/* Start-up list offset 76, shut-down list offset 88 in the chip config. */
#define SIPA_CFG_STARTUP	76
#define SIPA_CFG_SHUTDOWN	88

static int sia81xx_power_on(struct sia81xx *sia)
{
	const u8 *cfg, *data;
	size_t len;
	int ret;

	ret = sia81xx_load_fw(sia);
	if (ret)
		return ret;

	cfg = sia81xx_chip_cfg(sia, &data, &len);
	if (!cfg) {
		dev_err(sia->dev, "no %s settings for channel %u in %s\n",
			sia81xx_type_name(sia->type), sia->channel, sia->fw_name);
		return -EINVAL;
	}

	gpiod_set_value_cansleep(sia->reset, 0);
	/* power-up time is over 1 ms, then the gain ramps for about 39 ms */
	fsleep(1000);

	if (!sia->chip_id) {
		ret = regmap_read(sia->regmap, SIA81XX_REG_ID, &sia->chip_id);
		if (ret || sia81xx_type_from_id(sia->chip_id) != sia->type) {
			dev_err(sia->dev, "unexpected chip id 0x%02x (%d)\n",
				sia->chip_id, ret);
			sia->chip_id = 0;
			gpiod_set_value_cansleep(sia->reset, 1);
			return ret ?: -ENODEV;
		}
		dev_info(sia->dev, "%s (id 0x%02x), channel %u\n",
			 sia81xx_type_name(sia->type), sia->chip_id, sia->channel);
	}
	msleep(39);

	ret = sia81xx_run_list(sia, cfg + SIPA_CFG_STARTUP, data, len);
	if (ret)
		dev_err(sia->dev, "start-up failed: %d\n", ret);
	return ret;
}

static void sia81xx_power_off(struct sia81xx *sia)
{
	const u8 *cfg, *data;
	size_t len;

	if (sia->fw) {
		cfg = sia81xx_chip_cfg(sia, &data, &len);
		if (cfg)
			sia81xx_run_list(sia, cfg + SIPA_CFG_SHUTDOWN, data, len);
	}
	gpiod_set_value_cansleep(sia->reset, 1);
}

/*
 * The amplifiers take their input from the codec's EAR and AUX outputs.
 * Switching them on together with that path pops at the first playback
 * after boot, when PulseAudio probes the card with short opens. Wait for
 * the path to settle first; a stream that is gone by then never powers
 * the amplifiers at all.
 */
#define SIA81XX_ON_DELAY_MS	150

static void sia81xx_on_work(struct work_struct *work)
{
	struct sia81xx *sia = container_of(work, struct sia81xx, on_work.work);

	mutex_lock(&sia->lock);
	if (sia->wanted && !sia->powered)
		sia->powered = !sia81xx_power_on(sia);
	mutex_unlock(&sia->lock);
}

static int sia81xx_drv_event(struct snd_soc_dapm_widget *w,
			     struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct sia81xx *sia = snd_soc_component_get_drvdata(component);

	switch (event) {
	case SND_SOC_DAPM_POST_PMU:
		mutex_lock(&sia->lock);
		sia->wanted = true;
		mutex_unlock(&sia->lock);
		schedule_delayed_work(&sia->on_work,
				      msecs_to_jiffies(SIA81XX_ON_DELAY_MS));
		break;
	case SND_SOC_DAPM_PRE_PMD:
		mutex_lock(&sia->lock);
		sia->wanted = false;
		mutex_unlock(&sia->lock);
		cancel_delayed_work_sync(&sia->on_work);
		mutex_lock(&sia->lock);
		if (sia->powered)
			sia81xx_power_off(sia);
		sia->powered = false;
		mutex_unlock(&sia->lock);
		break;
	}

	return 0;
}

static const struct snd_soc_dapm_widget sia81xx_dapm_widgets[] = {
	SND_SOC_DAPM_INPUT("IN"),
	SND_SOC_DAPM_OUT_DRV_E("DRV", SND_SOC_NOPM, 0, 0, NULL, 0,
			       sia81xx_drv_event,
			       SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUTPUT("OUT"),
};

static const struct snd_soc_dapm_route sia81xx_dapm_routes[] = {
	{ "DRV", NULL, "IN" },
	{ "OUT", NULL, "DRV" },
};

static const struct snd_soc_component_driver sia81xx_component = {
	.dapm_widgets = sia81xx_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(sia81xx_dapm_widgets),
	.dapm_routes = sia81xx_dapm_routes,
	.num_dapm_routes = ARRAY_SIZE(sia81xx_dapm_routes),
	.endianness = 1,
};

static void sia81xx_release_fw(void *data)
{
	struct sia81xx *sia = data;

	release_firmware(sia->fw);
}

static int sia81xx_i2c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct sia81xx *sia;
	int ret;

	sia = devm_kzalloc(dev, sizeof(*sia), GFP_KERNEL);
	if (!sia)
		return -ENOMEM;

	sia->dev = dev;
	mutex_init(&sia->lock);
	i2c_set_clientdata(client, sia);

	sia->fw_name = "sipa.bin";
	of_property_read_string(dev->of_node, "firmware-name", &sia->fw_name);
	of_property_read_u32(dev->of_node, "si-in,channel", &sia->channel);
	if (sia->channel >= SIPA_CHANNELS)
		return dev_err_probe(dev, -EINVAL, "bad channel %u\n", sia->channel);

	sia->regmap = devm_regmap_init_i2c(client, &sia81xx_regmap);
	if (IS_ERR(sia->regmap))
		return PTR_ERR(sia->regmap);

	/* active low: asserted keeps the amplifier off */
	sia->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(sia->reset))
		return dev_err_probe(dev, PTR_ERR(sia->reset), "no reset gpio\n");

	/*
	 * Taking the chip out of reset turns its output stage on with the
	 * default gain, which pops in the speakers. Do not do that just to
	 * read the ID: the compatible names the part, and the ID is checked
	 * the first time the amplifier is powered for playback.
	 */
	sia->type = (uintptr_t)device_get_match_data(dev);

	ret = devm_add_action_or_reset(dev, sia81xx_release_fw, sia);
	if (ret)
		return ret;

	ret = devm_delayed_work_autocancel(dev, &sia->on_work, sia81xx_on_work);
	if (ret)
		return ret;

	return devm_snd_soc_register_component(dev, &sia81xx_component, NULL, 0);
}

static const struct of_device_id sia81xx_of_match[] = {
	{ .compatible = "si-in,sia8159", .data = (void *)SIPA_TYPE_SIA8159 },
	{ }
};
MODULE_DEVICE_TABLE(of, sia81xx_of_match);

static struct i2c_driver sia81xx_i2c_driver = {
	.driver = {
		.name = "sia81xx",
		.of_match_table = sia81xx_of_match,
	},
	.probe = sia81xx_i2c_probe,
};
module_i2c_driver(sia81xx_i2c_driver);

MODULE_DESCRIPTION("SI-IN SIA81xx class-D amplifier driver");
MODULE_LICENSE("GPL");
