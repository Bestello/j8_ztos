// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung AMS604RM01 panel (6.0" 720x1480 Super AMOLED) with S6E8AA5X01 controller.
 * Used on Samsung Galaxy J8 (2018) SM-J810G (j8y18lte, lcd_id=0x810000).
 *
 * Modeled on mainline panel-samsung-s6e8aa5x01-ams561ra01.c using init commands,
 * timings, and AID dimming table from J8's downstream AMS604RM01 dtsi.
 */

#include <linux/backlight.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

/* Manufacturer Command Set */
#define MCS_AIDCTL		0xb2
#define MCS_ADAPTIVECTL		0xb5
#define MCS_ELVSS		0xb6
#define MCS_TEMPERCTL		0xb8
#define MCS_PENTILE		0xc0
#define MCS_GAMMACTL		0xca
#define MCS_LTPSCTL		0xcb
#define MCS_PCD			0xcc
#define MCS_ERRFLAG		0xe7
#define MCS_ACCESSPROT		0xf0
#define MCS_DISPCTL		0xf2
#define MCS_GAMMAUPD		0xf7

/*
 * shortcut: AID-only dimming (5..183 cd/m^2, 51 distinct steps) with unity
 * Gamma 2.2 baseline; add MTP OTP Smart Dimming gamma + ELVSS (0xb6) after
 * first light-up on hardware to unlock the 183..360 cd/m^2 top end.
 */
static const u8 s6e8aa5x01_ams604rm01_aid[][3] = {
	{ MCS_AIDCTL, 0x05, 0xad }, /*   5 */ { MCS_AIDCTL, 0x05, 0x9e }, /*   6 */ { MCS_AIDCTL, 0x05, 0x90 }, /*   7 */
	{ MCS_AIDCTL, 0x05, 0x8a }, /*   8 */ { MCS_AIDCTL, 0x05, 0x7c }, /*   9 */ { MCS_AIDCTL, 0x05, 0x6e }, /*  10 */
	{ MCS_AIDCTL, 0x05, 0x60 }, /*  11 */ { MCS_AIDCTL, 0x05, 0x50 }, /*  12 */ { MCS_AIDCTL, 0x05, 0x4b }, /*  13 */
	{ MCS_AIDCTL, 0x05, 0x3d }, /*  14 */ { MCS_AIDCTL, 0x05, 0x2f }, /*  15 */ { MCS_AIDCTL, 0x05, 0x20 }, /*  16 */
	{ MCS_AIDCTL, 0x05, 0x1a }, /*  17 */ { MCS_AIDCTL, 0x04, 0xfd }, /*  19 */ { MCS_AIDCTL, 0x04, 0xf1 }, /*  20 */
	{ MCS_AIDCTL, 0x04, 0xdf }, /*  21 */ { MCS_AIDCTL, 0x04, 0xce }, /*  22 */ { MCS_AIDCTL, 0x04, 0xb0 }, /*  24 */
	{ MCS_AIDCTL, 0x04, 0x9f }, /*  25 */ { MCS_AIDCTL, 0x04, 0x7e }, /*  27 */ { MCS_AIDCTL, 0x04, 0x5e }, /*  29 */
	{ MCS_AIDCTL, 0x04, 0x4d }, /*  30 */ { MCS_AIDCTL, 0x04, 0x2c }, /*  32 */ { MCS_AIDCTL, 0x04, 0x00 }, /*  34 */
	{ MCS_AIDCTL, 0x03, 0xda }, /*  37 */ { MCS_AIDCTL, 0x03, 0xbc }, /*  39 */ { MCS_AIDCTL, 0x03, 0x9b }, /*  41 */
	{ MCS_AIDCTL, 0x03, 0x6d }, /*  44 */ { MCS_AIDCTL, 0x03, 0x40 }, /*  47 */ { MCS_AIDCTL, 0x03, 0x10 }, /*  50 */
	{ MCS_AIDCTL, 0x02, 0xe9 }, /*  53 */ { MCS_AIDCTL, 0x02, 0xba }, /*  56 */ { MCS_AIDCTL, 0x02, 0x7c }, /*  60 */
	{ MCS_AIDCTL, 0x02, 0x3c }, /*  64 */ { MCS_AIDCTL, 0x02, 0x25 }, /*  68 */ { MCS_AIDCTL, 0x02, 0x25 }, /*  72 */
	{ MCS_AIDCTL, 0x02, 0x25 }, /*  77 */ { MCS_AIDCTL, 0x02, 0x25 }, /*  82 */ { MCS_AIDCTL, 0x02, 0x25 }, /*  87 */
	{ MCS_AIDCTL, 0x02, 0x25 }, /*  93 */ { MCS_AIDCTL, 0x02, 0x25 }, /*  98 */ { MCS_AIDCTL, 0x02, 0x25 }, /* 105 */
	{ MCS_AIDCTL, 0x02, 0x25 }, /* 111 */ { MCS_AIDCTL, 0x02, 0x20 }, /* 119 */ { MCS_AIDCTL, 0x01, 0xea }, /* 126 */
	{ MCS_AIDCTL, 0x01, 0x9c }, /* 134 */ { MCS_AIDCTL, 0x01, 0x50 }, /* 143 */ { MCS_AIDCTL, 0x01, 0x00 }, /* 152 */
	{ MCS_AIDCTL, 0x00, 0xaa }, /* 162 */ { MCS_AIDCTL, 0x00, 0x51 }, /* 172 */ { MCS_AIDCTL, 0x00, 0x10 }, /* 183 */
};

struct s6e8aa5x01_ams604rm01_ctx {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct backlight_device *bl;
	struct gpio_desc *reset_gpio;
	struct regulator *vdd;
};

static inline struct s6e8aa5x01_ams604rm01_ctx *to_ctx(struct drm_panel *panel)
{
	return container_of(panel, struct s6e8aa5x01_ams604rm01_ctx, panel);
}

static int s6e8aa5x01_ams604rm01_update_status(struct backlight_device *bl)
{
	struct s6e8aa5x01_ams604rm01_ctx *ctx = bl_get_data(bl);
	struct mipi_dsi_multi_context dsi = { .dsi = ctx->dsi };
	u16 lvl = backlight_get_brightness(bl);

	if (!ctx->panel.enabled)
		return 0;

	if (lvl >= ARRAY_SIZE(s6e8aa5x01_ams604rm01_aid))
		lvl = ARRAY_SIZE(s6e8aa5x01_ams604rm01_aid) - 1;

	mipi_dsi_dcs_write_seq_multi(&dsi, MCS_ACCESSPROT, 0x5a, 0x5a);
	mipi_dsi_dcs_write_buffer_multi(&dsi, s6e8aa5x01_ams604rm01_aid[lvl],
					sizeof(s6e8aa5x01_ams604rm01_aid[lvl]));
	mipi_dsi_dcs_write_seq_multi(&dsi, MCS_GAMMAUPD, 0x03);
	mipi_dsi_dcs_write_seq_multi(&dsi, MCS_ACCESSPROT, 0xa5, 0xa5);

	return dsi.accum_err;
}

static int s6e8aa5x01_ams604rm01_prepare(struct drm_panel *panel)
{
	struct s6e8aa5x01_ams604rm01_ctx *ctx = to_ctx(panel);
	struct device *dev = &ctx->dsi->dev;
	struct mipi_dsi_multi_context dsi = { .dsi = ctx->dsi };
	u16 lvl = backlight_get_brightness(ctx->bl);
	int ret;

	ret = regulator_enable(ctx->vdd);
	if (ret < 0) {
		dev_err(dev, "failed to enable vdd regulator: %d\n", ret);
		return ret;
	}

	if (lvl >= ARRAY_SIZE(s6e8aa5x01_ams604rm01_aid))
		lvl = ARRAY_SIZE(s6e8aa5x01_ams604rm01_aid) - 1;

	/*
	 * Use soft sleep/wake in LP11 instead of pulsing reset-gpios: pulsing
	 * tlmm 50 flips reg 0xcd from 0x00 to 0x01 and causes horizontal bars.
	 */
	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_set_display_off_multi(&dsi);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi);
	mipi_dsi_msleep(&dsi, 120);

	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi);
	mipi_dsi_msleep(&dsi, 100);
	mipi_dsi_generic_write_seq_multi(&dsi, MCS_ACCESSPROT, 0x5a, 0x5a);
	mipi_dsi_generic_write_seq_multi(&dsi, MCS_GAMMACTL,
					 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
					 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
					 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
					 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
					 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
					 0x00, 0x00, 0x00);
	mipi_dsi_generic_write_multi(&dsi, s6e8aa5x01_ams604rm01_aid[lvl],
				     sizeof(s6e8aa5x01_ams604rm01_aid[lvl]));
	mipi_dsi_generic_write_seq_multi(&dsi, MCS_PENTILE, 0xd8, 0xd8, 0x00);
	mipi_dsi_generic_write_seq_multi(&dsi, MCS_PCD, 0x4c);
	mipi_dsi_generic_write_seq_multi(&dsi, MCS_ERRFLAG, 0xed, 0xc7, 0x23, 0x67);
	mipi_dsi_generic_write_seq_multi(&dsi, MCS_DISPCTL, 0x0a, 0x0e, 0xb9, 0x01);
	mipi_dsi_generic_write_seq_multi(&dsi, MCS_GAMMAUPD, 0x03);
	mipi_dsi_generic_write_seq_multi(&dsi, MCS_ACCESSPROT, 0xa5, 0xa5);
	mipi_dsi_msleep(&dsi, 120);
	mipi_dsi_dcs_set_display_on_multi(&dsi);
	ctx->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	if (dsi.accum_err)
		dev_err(dev, "panel init failed: %d\n", dsi.accum_err);
	return dsi.accum_err;
}

static int s6e8aa5x01_ams604rm01_unprepare(struct drm_panel *panel)
{
	/* Keep reset deasserted and vdd up; disable() already sent 0x28/0x10. */
	return 0;
}

static int s6e8aa5x01_ams604rm01_enable(struct drm_panel *panel)
{
	return 0;
}

static int s6e8aa5x01_ams604rm01_disable(struct drm_panel *panel)
{
	struct s6e8aa5x01_ams604rm01_ctx *ctx = to_ctx(panel);
	struct mipi_dsi_multi_context dsi = { .dsi = ctx->dsi };

	mipi_dsi_dcs_set_display_off_multi(&dsi);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi);
	mipi_dsi_msleep(&dsi, 120);

	return dsi.accum_err;
}

static const struct drm_display_mode s6e8aa5x01_ams604rm01_mode = {
	.clock = (720 + 172 + 12 + 20) * (1480 + 14 + 5 + 5) * 60 / 1000,
	.hdisplay = 720,
	.hsync_start = 720 + 172,
	.hsync_end = 720 + 172 + 12,
	.htotal = 720 + 172 + 12 + 20,
	.vdisplay = 1480,
	.vsync_start = 1480 + 14,
	.vsync_end = 1480 + 14 + 5,
	.vtotal = 1480 + 14 + 5 + 5,
	.width_mm = 67,
	.height_mm = 138,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int s6e8aa5x01_ams604rm01_get_modes(struct drm_panel *panel,
					   struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector,
						    &s6e8aa5x01_ams604rm01_mode);
}

static const struct backlight_ops s6e8aa5x01_ams604rm01_bl_ops = {
	.update_status = s6e8aa5x01_ams604rm01_update_status,
};

static const struct drm_panel_funcs s6e8aa5x01_ams604rm01_panel_funcs = {
	.prepare = s6e8aa5x01_ams604rm01_prepare,
	.unprepare = s6e8aa5x01_ams604rm01_unprepare,
	.enable = s6e8aa5x01_ams604rm01_enable,
	.disable = s6e8aa5x01_ams604rm01_disable,
	.get_modes = s6e8aa5x01_ams604rm01_get_modes,
};

static int s6e8aa5x01_ams604rm01_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct s6e8aa5x01_ams604rm01_ctx *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct s6e8aa5x01_ams604rm01_ctx, panel,
				   &s6e8aa5x01_ams604rm01_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	ctx->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(ctx->vdd))
		return dev_err_probe(dev, PTR_ERR(ctx->vdd),
				     "failed to get vdd regulator\n");

	ctx->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "failed to get reset-gpios\n");

	ctx->bl = devm_backlight_device_register(dev, dev_name(dev), dev, ctx,
						 &s6e8aa5x01_ams604rm01_bl_ops,
						 NULL);
	if (IS_ERR(ctx->bl))
		return dev_err_probe(dev, PTR_ERR(ctx->bl),
				     "failed to register backlight device\n");

	ctx->bl->props.type = BACKLIGHT_PLATFORM;
	ctx->bl->props.max_brightness = ARRAY_SIZE(s6e8aa5x01_ams604rm01_aid) - 1;
	ctx->bl->props.brightness = ctx->bl->props.max_brightness;

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_SYNC_PULSE;

	ctx->panel.prepare_prev_first = true;
	drm_panel_add(&ctx->panel);

	ret = devm_mipi_dsi_attach(dev, dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "failed to attach to DSI host\n");
	}

	return 0;
}

static void s6e8aa5x01_ams604rm01_remove(struct mipi_dsi_device *dsi)
{
	struct s6e8aa5x01_ams604rm01_ctx *ctx = mipi_dsi_get_drvdata(dsi);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id s6e8aa5x01_ams604rm01_of_device_id[] = {
	{ .compatible = "samsung,s6e8aa5x01-ams604rm01" },
	{ }
};
MODULE_DEVICE_TABLE(of, s6e8aa5x01_ams604rm01_of_device_id);

static struct mipi_dsi_driver s6e8aa5x01_ams604rm01_dsi_driver = {
	.probe = s6e8aa5x01_ams604rm01_probe,
	.remove = s6e8aa5x01_ams604rm01_remove,
	.driver = {
		.name = "panel-samsung-s6e8aa5x01-ams604rm01",
		.of_match_table = s6e8aa5x01_ams604rm01_of_device_id,
	},
};
module_mipi_dsi_driver(s6e8aa5x01_ams604rm01_dsi_driver);

MODULE_AUTHOR("j8_ztos port");
MODULE_DESCRIPTION("Samsung AMS604RM01 Panel with S6E8AA5X01 Controller");
MODULE_LICENSE("GPL");
