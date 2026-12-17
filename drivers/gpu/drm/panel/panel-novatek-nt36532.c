// SPDX-License-Identifier: GPL-2.0-only
/*
 * Novatek NT36532 based C-PHY DSC video mode panels, as used in the
 * Redmi Pad Pro 5G (BOE, 1600x2560).
 *
 * The refresh rate is changed by stretching the vertical front porch at
 * a fixed pixel clock, so all modes share the same link setup.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct nt36532_desc {
	const u8 *init;
	size_t init_len;
	const struct drm_display_mode *modes;
	unsigned int num_modes;
	unsigned int width_mm, height_mm;
};

struct nt36532 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset_gpio;
	struct drm_dsc_config dsc;
	const struct nt36532_desc *desc;
};

static inline struct nt36532 *to_nt36532(struct drm_panel *panel)
{
	return container_of(panel, struct nt36532, panel);
}

/* Each entry: delay after (ms), payload length, payload */
static const u8 boe_init[] = {
	0, 2, 0xff, 0x23,
	0, 2, 0xfb, 0x01,
	0, 2, 0x00, 0x80,
	0, 2, 0x05, 0x22,
	0, 2, 0x06, 0x02,
	0, 2, 0x07, 0x00,
	0, 2, 0x08, 0x01,
	0, 2, 0x09, 0xc2,
	0, 2, 0x0a, 0x1d,
	0, 2, 0x0b, 0x1d,
	0, 2, 0x0c, 0xa8,
	0, 2, 0x0d, 0x05,
	0, 2, 0x10, 0x00,
	0, 2, 0x11, 0x02,
	0, 2, 0x12, 0x80,
	0, 2, 0x15, 0x84,
	0, 2, 0x16, 0x15,
	0, 2, 0x19, 0x00,
	0, 2, 0x1a, 0x04,
	0, 2, 0x1b, 0x08,
	0, 2, 0x1c, 0x0c,
	0, 2, 0x1d, 0x10,
	0, 2, 0x1e, 0x14,
	0, 2, 0x1f, 0x18,
	0, 2, 0x20, 0x1c,
	0, 2, 0x21, 0x20,
	0, 2, 0x22, 0x24,
	0, 2, 0x23, 0x28,
	0, 2, 0x24, 0x2c,
	0, 2, 0x25, 0x30,
	0, 2, 0x26, 0x34,
	0, 2, 0x27, 0x38,
	0, 2, 0x28, 0x3c,
	0, 2, 0x29, 0x10,
	0, 2, 0x2a, 0x20,
	0, 2, 0x2b, 0x20,
	0, 2, 0x30, 0xff,
	0, 2, 0x31, 0xfe,
	0, 2, 0x32, 0xfd,
	0, 2, 0x33, 0xfc,
	0, 2, 0x34, 0xfa,
	0, 2, 0x35, 0xf8,
	0, 2, 0x36, 0xf7,
	0, 2, 0x37, 0xf3,
	0, 2, 0x38, 0xf0,
	0, 2, 0x39, 0xee,
	0, 2, 0x3a, 0xec,
	0, 2, 0x3b, 0xea,
	0, 2, 0x3d, 0xe9,
	0, 2, 0x3f, 0xe7,
	0, 2, 0x40, 0xe6,
	0, 2, 0x41, 0xe4,
	0, 2, 0x45, 0xff,
	0, 2, 0x46, 0xfd,
	0, 2, 0x47, 0xfb,
	0, 2, 0x48, 0xf7,
	0, 2, 0x49, 0xf3,
	0, 2, 0x4a, 0xeb,
	0, 2, 0x4b, 0xe3,
	0, 2, 0x4c, 0xda,
	0, 2, 0x4d, 0xd4,
	0, 2, 0x4e, 0xcd,
	0, 2, 0x4f, 0xc8,
	0, 2, 0x50, 0xbe,
	0, 2, 0x51, 0xb2,
	0, 2, 0x52, 0xaa,
	0, 2, 0x53, 0x65,
	0, 2, 0x54, 0x60,
	0, 2, 0x58, 0xff,
	0, 2, 0x59, 0xfd,
	0, 2, 0x5a, 0xfc,
	0, 2, 0x5b, 0xf9,
	0, 2, 0x5c, 0xf6,
	0, 2, 0x5d, 0xf2,
	0, 2, 0x5e, 0xeb,
	0, 2, 0x5f, 0xd7,
	0, 2, 0x60, 0xd2,
	0, 2, 0x61, 0xcd,
	0, 2, 0x62, 0xc9,
	0, 2, 0x63, 0xc6,
	0, 2, 0x64, 0xc2,
	0, 2, 0x65, 0xbe,
	0, 2, 0x66, 0xb2,
	0, 2, 0x67, 0xaf,
	0, 2, 0xff, 0xd0,
	0, 2, 0xfb, 0x01,
	0, 2, 0x09, 0xff,
	0, 2, 0x00, 0xff,
	0, 2, 0x1c, 0x99,
	0, 2, 0x1d, 0x09,
	0, 2, 0x02, 0x32,
	0, 2, 0xff, 0x24,
	0, 2, 0xfb, 0x01,
	0, 4, 0x92, 0x4d, 0x01, 0xb2,
	0, 4, 0xaa, 0xff, 0xff, 0xff,
	0, 2, 0xff, 0x25,
	0, 2, 0xfb, 0x01,
	0, 2, 0xc1, 0x4b,
	0, 2, 0xc2, 0x2c,
	0, 2, 0xff, 0x26,
	0, 2, 0xfb, 0x01,
	0, 2, 0x16, 0x10,
	0, 2, 0x1d, 0x00,
	0, 2, 0xc9, 0x00,
	0, 2, 0xcb, 0x00,
	0, 3, 0xcd, 0x50, 0x58,
	0, 3, 0xce, 0x4d, 0x58,
	0, 2, 0xff, 0x27,
	0, 2, 0xfb, 0x01,
	0, 2, 0x13, 0x00,
	0, 2, 0x14, 0x22,
	0, 2, 0xd0, 0x21,
	0, 2, 0xd1, 0x84,
	0, 2, 0xd2, 0x30,
	0, 2, 0xd4, 0x08,
	0, 2, 0xde, 0x43,
	0, 2, 0xdf, 0x02,
	0, 2, 0xff, 0x2a,
	0, 2, 0xfb, 0x01,
	0, 2, 0x67, 0x9e,
	0, 2, 0x68, 0x88,
	0, 2, 0x6a, 0x9e,
	0, 2, 0x6d, 0x9e,
	0, 2, 0x7f, 0x9e,
	0, 2, 0xff, 0x10,
	0, 2, 0xfb, 0x01,
	0, 3, 0x51, 0x0f, 0xff,
	0, 2, 0x53, 0x2c,
	0, 2, 0x55, 0x00,
	0, 7, 0x3b, 0x03, 0xac, 0x1a, 0x04, 0x04, 0x00,
	0, 2, 0x90, 0x13,
	0, 17, 0x91, 0xab, 0xa8, 0x00, 0x14, 0xd2, 0x00, 0x00, 0x00, 0x02, 0x2b, 0x00, 0x0b, 0x05, 0x7a, 0x03, 0x68,
	0, 3, 0x92, 0x10, 0xe0,
	0, 2, 0x9d, 0x01,
	0, 2, 0xb2, 0x91,
	0, 2, 0xb3, 0x00,
	120, 2, 0x11, 0x00,
	0, 2, 0x29, 0x00,
	0, 2, 0xff, 0x2a,
	0, 3, 0x5e, 0x00, 0x52,
};

#define NT36532_HFP	30
#define NT36532_HSA	10
#define NT36532_HBP	20
#define NT36532_VSA	2
#define NT36532_VBP	170
#define NT36532_HTOTAL	(1600 + NT36532_HFP + NT36532_HSA + NT36532_HBP)
/* Pixel clock of the stock 60 Hz timing: front porch 2784 lines */
#define NT36532_CLOCK	(NT36532_HTOTAL * (2560 + 2784 + NT36532_VSA + NT36532_VBP) * 60 / 1000)

#define NT36532_MODE(vfp)						\
	{								\
		.clock = NT36532_CLOCK,					\
		.hdisplay = 1600,					\
		.hsync_start = 1600 + NT36532_HFP,			\
		.hsync_end = 1600 + NT36532_HFP + NT36532_HSA,		\
		.htotal = NT36532_HTOTAL,				\
		.vdisplay = 2560,					\
		.vsync_start = 2560 + (vfp),				\
		.vsync_end = 2560 + (vfp) + NT36532_VSA,		\
		.vtotal = 2560 + (vfp) + NT36532_VSA + NT36532_VBP,	\
		.width_mm = 163,					\
		.height_mm = 261,					\
		.type = DRM_MODE_TYPE_DRIVER,				\
	}

static const struct drm_display_mode nt36532_modes[] = {
	/*
	 * 90 Hz (front porch 945) garbles the picture and stalls touch: left
	 * out until the panel side of the switch is understood.
	 */
	NT36532_MODE(26),	/* 120 Hz */
	NT36532_MODE(2784),	/* 60 Hz */
};

static void nt36532_reset(struct nt36532 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
}

static int nt36532_init(struct nt36532 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	struct drm_dsc_picture_parameter_set pps;
	const u8 *p = ctx->desc->init, *end = p + ctx->desc->init_len;
	int sent = 0;

	nt36532_reset(ctx);

	while (p < end && !dsi_ctx.accum_err) {
		u8 wait = p[0], len = p[1];

		mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, p + 2, len);
		if (!dsi_ctx.accum_err)
			sent++;
		if (wait)
			mipi_dsi_msleep(&dsi_ctx, wait);
		p += 2 + len;
	}

	drm_dsc_pps_payload_pack(&pps, &ctx->dsc);
	mipi_dsi_picture_parameter_set_multi(&dsi_ctx, &pps);

	if (dsi_ctx.accum_err)
		dev_err(&ctx->dsi->dev, "init failed: %d after %d commands\n",
			dsi_ctx.accum_err, sent);

	return dsi_ctx.accum_err;
}

static int nt36532_prepare(struct drm_panel *panel)
{
	struct nt36532 *ctx = to_nt36532(panel);
	int tries = 3, ret;

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	/*
	 * The first command after boot occasionally times out. The panel is
	 * then left uninitialised, and so is the touch controller inside it,
	 * until the next power cycle: reset it and start over.
	 */
	do {
		ret = nt36532_init(ctx);
	} while (ret && --tries);

	if (ret)
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);

	return ret;
}

static int nt36532_unprepare(struct drm_panel *panel)
{
	struct nt36532 *ctx = to_nt36532(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 60);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);

	return 0;
}

static int nt36532_get_modes(struct drm_panel *panel,
			     struct drm_connector *connector)
{
	struct nt36532 *ctx = to_nt36532(panel);
	unsigned int i;

	for (i = 0; i < ctx->desc->num_modes; i++) {
		struct drm_display_mode *mode;

		mode = drm_mode_duplicate(connector->dev, &ctx->desc->modes[i]);
		if (!mode)
			return -ENOMEM;

		drm_mode_set_name(mode);
		if (i == 0)
			mode->type |= DRM_MODE_TYPE_PREFERRED;
		drm_mode_probed_add(connector, mode);
	}

	connector->display_info.width_mm = ctx->desc->width_mm;
	connector->display_info.height_mm = ctx->desc->height_mm;
	connector->display_info.bpc = 10;

	return ctx->desc->num_modes;
}

static const struct drm_panel_funcs nt36532_panel_funcs = {
	.prepare = nt36532_prepare,
	.unprepare = nt36532_unprepare,
	.get_modes = nt36532_get_modes,
};

static const struct nt36532_desc boe_desc = {
	.init = boe_init,
	.init_len = sizeof(boe_init),
	.modes = nt36532_modes,
	.num_modes = ARRAY_SIZE(nt36532_modes),
	.width_mm = 163,
	.height_mm = 261,
};

static int nt36532_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct nt36532 *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct nt36532, panel,
				   &nt36532_panel_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->desc = of_device_get_match_data(dev);
	if (!ctx->desc)
		return -ENODEV;

	/* The bootloader leaves the panel running; keep it out of reset */
	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "failed to get reset gpio\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 2;
	ctx->dsc.slice_height = 20;
	ctx->dsc.slice_width = 800;
	ctx->dsc.slice_count = 1600 / 800;
	ctx->dsc.bits_per_component = 10;
	ctx->dsc.bits_per_pixel = 8 << 4;
	ctx->dsc.block_pred_enable = true;

	dsi->lanes = 3;
	dsi->format = MIPI_DSI_FMT_RGB888;
	/* C-PHY has no clock lane, so never force one into HS */
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_MODE_LPM |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS |
			  MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT;
	dsi->dsc = &ctx->dsc;

	ctx->panel.prepare_prev_first = true;

	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get backlight\n");

	ret = devm_drm_panel_add(dev, &ctx->panel);
	if (ret)
		return ret;

	ret = devm_mipi_dsi_attach(dev, dsi);
	if (ret)
		return dev_err_probe(dev, ret, "failed to attach to DSI host\n");

	return 0;
}

static const struct of_device_id nt36532_of_match[] = {
	{ .compatible = "xiaomi,ruan-nt36532-boe", .data = &boe_desc },
	{ }
};
MODULE_DEVICE_TABLE(of, nt36532_of_match);

static struct mipi_dsi_driver nt36532_driver = {
	.probe = nt36532_probe,
	.driver = {
		.name = "panel-novatek-nt36532",
		.of_match_table = nt36532_of_match,
	},
};
module_mipi_dsi_driver(nt36532_driver);

MODULE_DESCRIPTION("Novatek NT36532 C-PHY DSC panel driver");
MODULE_LICENSE("GPL");
