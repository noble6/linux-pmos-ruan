// SPDX-License-Identifier: GPL-2.0-only
/*
 * Novatek NT36532 touchscreen (SPI, firmware downloaded by the host).
 *
 * Protocol from the Novatek NT36xxx driver,
 * Copyright (C) 2010 - 2022 Novatek, Inc.
 */

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include <drm/drm_panel.h>

#define NT_SPI_WRITE		0x80
#define NT_SET_PAGE		0xff

#define NT_ENG_RST		0x7fff80
#define NT_SWRST_SIF		0x1fb43e
#define NT_CHIP_ID		0x1fb104
#define NT_ENB_CASC		0x1fb12c
#define NT_G_ILM_CRC		0x1fb500
#define NT_G_DLM_CRC		0x1fb504
#define NT_BOOT_RDY		0x1fb50d
#define NT_ILM_LENGTH		0x1fb518
#define NT_ILM_DES		0x1fb528
#define NT_DLM_DES		0x1fb52c
#define NT_DLM_LENGTH		0x1fb530
#define NT_TX_AUTO_COPY		0x1fc925
#define NT_EVENT_BUF		0x125800

#define NT_EVENT_HOST_CMD	0x50
#define NT_EVENT_RESET_STATE	0x60
#define NT_EVENT_FW_INFO	0x78

#define NT_MAX_XFER		(63 * 1024)
#define NT_POINT_LEN		108
#define NT_POINT_SUM_LEN	65
#define NT_MAX_FINGERS		10
#define NT_MAX_X		16000
#define NT_MAX_Y		25600

struct nt36532 {
	struct spi_device *spi;
	struct input_dev *input;
	struct touchscreen_properties prop;
	const char *fw_name;
	u8 *tx;
	u8 *rx;
	struct drm_panel_follower follower;
	struct work_struct fw_work;
	struct mutex lock;	/* serialises firmware loads and irq state */
	bool running;
	bool identified;
};

struct nt36532_part {
	u32 bin;
	u32 sram;
	u32 size;
	u32 crc;
};

static int nt36532_write(struct nt36532 *ts, u8 reg, const void *data, size_t len)
{
	ts->tx[0] = reg | NT_SPI_WRITE;
	memcpy(ts->tx + 1, data, len);
	return spi_write(ts->spi, ts->tx, len + 1);
}

/* One dummy byte follows the address on reads. */
static int nt36532_read(struct nt36532 *ts, u8 reg, void *data, size_t len)
{
	struct spi_transfer xfer = {
		.tx_buf = ts->tx,
		.rx_buf = ts->rx,
		.len = len + 2,
	};
	int ret;

	memset(ts->tx, 0, len + 2);
	ts->tx[0] = reg & 0x7f;
	ret = spi_sync_transfer(ts->spi, &xfer, 1);
	if (!ret)
		memcpy(data, ts->rx + 2, len);
	return ret;
}

static int nt36532_set_page(struct nt36532 *ts, u32 addr)
{
	u8 page[2] = { addr >> 15, addr >> 7 };

	return nt36532_write(ts, NT_SET_PAGE, page, sizeof(page));
}

static int nt36532_write_at(struct nt36532 *ts, u32 addr, const void *data, size_t len)
{
	return nt36532_set_page(ts, addr) ?: nt36532_write(ts, addr & 0x7f, data, len);
}

static int nt36532_write_byte(struct nt36532 *ts, u32 addr, u8 val)
{
	return nt36532_write_at(ts, addr, &val, 1);
}

static int nt36532_read_at(struct nt36532 *ts, u32 addr, void *data, size_t len)
{
	return nt36532_set_page(ts, addr) ?: nt36532_read(ts, addr & 0x7f, data, len);
}

static int nt36532_bootloader_reset(struct nt36532 *ts)
{
	int ret = nt36532_write_byte(ts, NT_SWRST_SIF, 0x69);

	usleep_range(5000, 6000);
	return ret;
}

static int nt36532_identify(struct nt36532 *ts)
{
	static const u8 zero[6];
	u8 id[6], casc;
	int tries, ret;

	for (tries = 0; tries < 5; tries++) {
		ret = nt36532_bootloader_reset(ts);
		if (ret)
			return ret;
		ret = nt36532_write_at(ts, NT_CHIP_ID, zero, sizeof(zero));
		if (ret)
			return ret;
		ret = nt36532_read(ts, NT_CHIP_ID & 0x7f, id, sizeof(id));
		if (ret)
			return ret;
		if (id[3] == 0x32 && id[4] == 0x65 && id[5] == 0x03)
			break;
		msleep(10);
	}
	if (tries == 5)
		return dev_err_probe(&ts->spi->dev, -ENODEV, "unknown chip %6ph\n", id);

	ret = nt36532_read_at(ts, NT_ENB_CASC, &casc, 1);
	if (ret)
		return ret;
	/* Only the cascade memory map is known to work. */
	if (casc & 1)
		return dev_err_probe(&ts->spi->dev, -ENODEV, "single chip not supported\n");

	return 0;
}

static int nt36532_parse(struct nt36532 *ts, const struct firmware *fw,
			 struct nt36532_part *parts, unsigned int max)
{
	unsigned int info, ovly, n, i;
	const u8 *d = fw->data;
	u32 end, pos;

	if (fw->size < 0x200)
		return -EINVAL;

	end = get_unaligned_le32(d);
	if (end > fw->size || end < 0x40 || !(d[0x20] & 0x02) || (d[0x29] & 1))
		return -EINVAL;

	/* Cascade images: the second header replaces the last info section. */
	info = DIV_ROUND_UP(end / 2 - 0x30, 0x10) + 1;
	ovly = (d[0x28] & 0x10) ? d[0x28] & 0x0f : 0;
	n = 2 + info + ovly;
	if (n > max)
		return -EINVAL;

	for (i = 0; i < n; i++) {
		struct nt36532_part *p = &parts[i];

		if (i < 2) {
			p->bin = get_unaligned_le32(d + i * 12);
			p->sram = get_unaligned_le32(d + i * 12 + 4);
			p->size = get_unaligned_le32(d + i * 12 + 8);
			p->crc = get_unaligned_le32(d + 0x18 + i * 4);
			goto check;
		}

		if (i < 2 + info)
			pos = i == 1 + info ? end - 0x10 : 0x30 + 0x10 * (i - 2);
		else
			pos = parts[1].bin + 0x10 * (i - 2 - info);
		if (pos > fw->size - 0x10)
			return -EINVAL;
		p->sram = get_unaligned_le32(d + pos);
		p->size = get_unaligned_le32(d + pos + 4);
		p->bin = get_unaligned_le32(d + pos + 8);
		p->crc = get_unaligned_le32(d + pos + 12);
check:
		if (p->bin > fw->size || p->size >= fw->size - p->bin)
			return -EINVAL;
	}

	return n;
}

static int nt36532_set_crc(struct nt36532 *ts, u32 des, u32 length, u32 golden,
			   const struct nt36532_part *p)
{
	u8 buf[4];
	int ret;

	put_unaligned_le32(p->sram, buf);
	ret = nt36532_write_at(ts, des, buf, 3);
	if (ret)
		return ret;
	put_unaligned_le32(p->size, buf);
	ret = nt36532_write_at(ts, length, buf, 3);
	if (ret)
		return ret;
	put_unaligned_le32(p->crc, buf);
	return nt36532_write_at(ts, golden, buf, 4);
}

static int nt36532_write_part(struct nt36532 *ts, const u8 *data,
			      const struct nt36532_part *p)
{
	/* The sizes in the image are one less than the length. */
	u32 left = p->size + 1, off = 0;
	int ret;

	while (left) {
		u32 len = min_t(u32, left, NT_MAX_XFER);

		ret = nt36532_write_at(ts, p->sram + off, data + p->bin + off, len);
		if (ret)
			return ret;
		off += len;
		left -= len;
	}
	return 0;
}

static int nt36532_download(struct nt36532 *ts, const struct firmware *fw,
			    const struct nt36532_part *parts, unsigned int n)
{
	static const u8 zero[6], crc_on[2] = { 0xae, 0x00 };
	unsigned int i;
	u8 val = 0xff;
	int ret;

	ret = nt36532_bootloader_reset(ts);
	if (ret)
		return ret;

	ret = nt36532_set_crc(ts, NT_ILM_DES, NT_ILM_LENGTH, NT_G_ILM_CRC, &parts[0]);
	if (ret)
		return ret;
	ret = nt36532_set_crc(ts, NT_DLM_DES, NT_DLM_LENGTH, NT_G_DLM_CRC, &parts[1]);
	if (ret)
		return ret;

	/* The first chip copies what it receives to the second one. */
	ret = nt36532_write_byte(ts, NT_TX_AUTO_COPY, 0x56);
	if (ret)
		return ret;

	for (i = 0; i < n; i++) {
		if (!parts[i].size)
			continue;
		ret = nt36532_write_part(ts, fw->data, &parts[i]);
		if (ret)
			return ret;
	}

	for (i = 0; i < 200; i++) {
		ret = nt36532_read_at(ts, NT_TX_AUTO_COPY, &val, 1);
		if (ret)
			return ret;
		if (!val)
			break;
		usleep_range(1000, 1500);
	}
	if (val)
		return -ETIMEDOUT;

	ret = nt36532_write_at(ts, NT_EVENT_BUF | NT_EVENT_RESET_STATE, zero, sizeof(zero));
	if (ret)
		return ret;
	ret = nt36532_write_at(ts, NT_EVENT_BUF | NT_EVENT_HOST_CMD, crc_on, sizeof(crc_on));
	if (ret)
		return ret;

	ret = nt36532_write_byte(ts, NT_BOOT_RDY, 1);
	if (ret)
		return ret;
	usleep_range(5000, 6000);

	for (i = 0; i < 20; i++) {
		ret = nt36532_read_at(ts, NT_EVENT_BUF | NT_EVENT_RESET_STATE, &val, 1);
		if (ret)
			return ret;
		if (val >= 0xa0 && val <= 0xaf)
			return 0;
		usleep_range(10000, 11000);
	}
	dev_err(&ts->spi->dev, "firmware did not start, state %#x\n", val);
	return -EIO;
}

static int nt36532_load_firmware(struct nt36532 *ts)
{
	struct nt36532_part parts[64];
	const struct firmware *fw;
	unsigned int tries;
	u8 info[38];
	int n, ret;

	ret = request_firmware(&fw, ts->fw_name, &ts->spi->dev);
	if (ret)
		return ret;

	n = nt36532_parse(ts, fw, parts, ARRAY_SIZE(parts));
	if (n < 0) {
		dev_err(&ts->spi->dev, "%s is not valid\n", ts->fw_name);
		ret = n;
		goto out;
	}

	for (tries = 0; tries < 3; tries++) {
		ret = nt36532_download(ts, fw, parts, n);
		if (!ret)
			break;
	}
	if (ret)
		goto out;

	/* This also leaves the page at the event buffer for the reports. */
	ret = nt36532_read_at(ts, NT_EVENT_BUF | NT_EVENT_FW_INFO, info, sizeof(info));
	if (ret)
		goto out;
	if (((info[0] + info[1]) & 0xff) != 0xff)
		dev_warn(&ts->spi->dev, "firmware info is not valid\n");
	dev_info(&ts->spi->dev, "firmware version %#x, %ux%u\n", info[0], info[2], info[3]);
out:
	release_firmware(fw);
	return ret;
}

static irqreturn_t nt36532_irq(int irq, void *data)
{
	struct nt36532 *ts = data;
	u8 buf[NT_POINT_LEN], sum = 0;
	unsigned int i;

	if (nt36532_read(ts, 0, buf, sizeof(buf)))
		return IRQ_HANDLED;

	for (i = 0; i < NT_POINT_SUM_LEN - 1; i++)
		sum += buf[i];
	if ((u8)-sum != buf[NT_POINT_SUM_LEN - 1]) {
		dev_dbg(&ts->spi->dev, "bad checksum, %6ph\n", buf);
		return IRQ_HANDLED;
	}

	for (i = 0; i < NT_MAX_FINGERS; i++) {
		const u8 *p = buf + i * 6;
		u8 id = p[0] >> 3, state = p[0] & 7;
		u16 x, y;

		if (!id || id > NT_MAX_FINGERS || (state != 1 && state != 2))
			continue;
		x = get_unaligned_be16(p + 1);
		y = get_unaligned_be16(p + 3);
		if (x >= NT_MAX_X || y >= NT_MAX_Y)
			continue;

		input_mt_slot(ts->input, id - 1);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(ts->input, &ts->prop, x, y, true);
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, max_t(u8, p[5], 1));
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);

	return IRQ_HANDLED;
}

static int nt36532_start(struct nt36532 *ts)
{
	int ret;

	mutex_lock(&ts->lock);
	if (ts->running) {
		mutex_unlock(&ts->lock);
		return 0;
	}
	if (!ts->identified) {
		ret = nt36532_identify(ts);
		if (ret) {
			mutex_unlock(&ts->lock);
			return ret;
		}
		ts->identified = true;
	}
	ret = nt36532_load_firmware(ts);
	if (!ret) {
		enable_irq(ts->spi->irq);
		ts->running = true;
	}
	mutex_unlock(&ts->lock);
	return ret;
}

static void nt36532_stop(struct nt36532 *ts)
{
	mutex_lock(&ts->lock);
	if (ts->running) {
		disable_irq(ts->spi->irq);
		ts->running = false;
	}
	mutex_unlock(&ts->lock);
}

static void nt36532_fw_work(struct work_struct *work)
{
	struct nt36532 *ts = container_of(work, struct nt36532, fw_work);
	int ret = nt36532_start(ts);

	if (ret)
		dev_err(&ts->spi->dev, "firmware reload failed: %d\n", ret);
}

/*
 * Touch and display share one TDDI chip: the panel reset wipes the touch
 * firmware, so load it again once the panel is up. The download takes a
 * while; do it off the display enable path.
 */
static int nt36532_panel_prepared(struct drm_panel_follower *follower)
{
	struct nt36532 *ts = container_of(follower, struct nt36532, follower);

	schedule_work(&ts->fw_work);
	return 0;
}

static int nt36532_panel_unpreparing(struct drm_panel_follower *follower)
{
	struct nt36532 *ts = container_of(follower, struct nt36532, follower);

	cancel_work_sync(&ts->fw_work);
	nt36532_stop(ts);
	return 0;
}

static const struct drm_panel_follower_funcs nt36532_follower_funcs = {
	.panel_prepared = nt36532_panel_prepared,
	.panel_unpreparing = nt36532_panel_unpreparing,
};

static void nt36532_cancel_work(void *data)
{
	struct nt36532 *ts = data;

	cancel_work_sync(&ts->fw_work);
}

static int nt36532_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct nt36532 *ts;
	int ret;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->spi = spi;
	mutex_init(&ts->lock);
	INIT_WORK(&ts->fw_work, nt36532_fw_work);
	ts->tx = devm_kzalloc(dev, NT_MAX_XFER + 2, GFP_KERNEL);
	ts->rx = devm_kzalloc(dev, 256, GFP_KERNEL);
	if (!ts->tx || !ts->rx)
		return -ENOMEM;

	ret = device_property_read_string(dev, "firmware-name", &ts->fw_name);
	if (ret)
		return dev_err_probe(dev, ret, "no firmware-name\n");

	spi->bits_per_word = 8;
	spi->mode = SPI_MODE_0;
	ret = spi_setup(spi);
	if (ret)
		return ret;

	ret = nt36532_write_byte(ts, NT_ENG_RST, 0x5a);
	if (ret)
		return dev_err_probe(dev, ret, "reset failed\n");
	msleep(11);

	/*
	 * When the bootloader leaves the display off (a power-on by the
	 * charger) the chip does not answer until the panel is brought up.
	 * As a panel follower, check again then instead of giving up.
	 */
	ret = nt36532_identify(ts);
	if (ret && !(ret == -ENODEV && drm_is_panel_follower(dev)))
		return ret;
	ts->identified = !ret;

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;
	ts->input->name = "Novatek NT36532 Touchscreen";
	ts->input->id.bustype = BUS_SPI;
	input_set_abs_params(ts->input, ABS_MT_POSITION_X, 0, NT_MAX_X - 1, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_Y, 0, NT_MAX_Y - 1, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	touchscreen_parse_properties(ts->input, true, &ts->prop);
	ret = input_mt_init_slots(ts->input, NT_MAX_FINGERS,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;

	ret = input_register_device(ts->input);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, spi->irq, NULL, nt36532_irq,
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					dev_name(dev), ts);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, nt36532_cancel_work, ts);
	if (ret)
		return ret;

	if (drm_is_panel_follower(dev)) {
		/* the firmware is loaded once the panel is prepared */
		ts->follower.funcs = &nt36532_follower_funcs;
		return devm_drm_panel_add_follower(dev, &ts->follower);
	}

	ret = nt36532_start(ts);
	if (ret)
		return dev_err_probe(dev, ret, "firmware download failed\n");

	return 0;
}

static const struct of_device_id nt36532_of_match[] = {
	{ .compatible = "novatek,nt36532-spi" },
	{ }
};
MODULE_DEVICE_TABLE(of, nt36532_of_match);

static const struct spi_device_id nt36532_id[] = {
	{ "nt36532-spi" },
	{ }
};
MODULE_DEVICE_TABLE(spi, nt36532_id);

static struct spi_driver nt36532_driver = {
	.driver = {
		.name = "nt36532",
		.of_match_table = nt36532_of_match,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.probe = nt36532_probe,
	.id_table = nt36532_id,
};
module_spi_driver(nt36532_driver);

MODULE_DESCRIPTION("Novatek NT36532 SPI touchscreen driver");
MODULE_LICENSE("GPL");
