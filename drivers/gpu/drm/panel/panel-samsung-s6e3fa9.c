// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung S6E3FA9 AMOLED Driver, DSI command mode, 1080x2400 @ 60 Hz.
 *
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct s6e3fa9 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct regulator_bulk_data supplies[2];
	struct gpio_desc *reset_gpio;
};

static inline struct s6e3fa9 *to_s6e3fa9(struct drm_panel *panel)
{
	return container_of(panel, struct s6e3fa9, panel);
}

#define s6e3fa9_key1_on(ctx)	mipi_dsi_dcs_write_seq_multi(ctx, 0xf0, 0x5a, 0x5a)
#define s6e3fa9_key1_off(ctx)	mipi_dsi_dcs_write_seq_multi(ctx, 0xf0, 0xa5, 0xa5)
#define s6e3fa9_key3_on(ctx)	mipi_dsi_dcs_write_seq_multi(ctx, 0xfc, 0x5a, 0x5a)
#define s6e3fa9_key3_off(ctx)	mipi_dsi_dcs_write_seq_multi(ctx, 0xfc, 0xa5, 0xa5)

static void s6e3fa9_reset(struct s6e3fa9 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
}

static int s6e3fa9_on(struct s6e3fa9 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 10);

	/* TE (vsync) on */
	s6e3fa9_key1_on(&dsi_ctx);
	mipi_dsi_dcs_set_tear_on_multi(&dsi_ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	s6e3fa9_key1_off(&dsi_ctx);

	/* Column / page address */
	mipi_dsi_dcs_set_column_address_multi(&dsi_ctx, 0, 1079);
	mipi_dsi_dcs_set_page_address_multi(&dsi_ctx, 0, 2399);

	/* ERR_FG setting */
	s6e3fa9_key1_on(&dsi_ctx);
	s6e3fa9_key3_on(&dsi_ctx);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xe5, 0x13);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xed, 0x00, 0x4c);
	s6e3fa9_key1_off(&dsi_ctx);
	s6e3fa9_key3_off(&dsi_ctx);

	/* TSP HSYNC setting */
	s6e3fa9_key1_on(&dsi_ctx);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb9, 0x00, 0x80, 0xe8, 0x09,
				     0x00, 0x00, 0x00, 0x11, 0x03);
	s6e3fa9_key1_off(&dsi_ctx);

	/* Brightness control on; level is set through the backlight device */
	s6e3fa9_key1_on(&dsi_ctx);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY, 0x20);
	s6e3fa9_key1_off(&dsi_ctx);

	/* Sleep-out needs 120 ms in total before display on */
	mipi_dsi_msleep(&dsi_ctx, 110);

	return dsi_ctx.accum_err;
}

static int s6e3fa9_prepare(struct drm_panel *panel)
{
	struct s6e3fa9 *ctx = to_s6e3fa9(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret < 0) {
		dev_err(dev, "Failed to enable regulators: %d\n", ret);
		return ret;
	}
	usleep_range(10000, 11000);

	s6e3fa9_reset(ctx);

	ret = s6e3fa9_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		return ret;
	}

	return 0;
}

static int s6e3fa9_enable(struct drm_panel *panel)
{
	struct s6e3fa9 *ctx = to_s6e3fa9(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);

	return dsi_ctx.accum_err;
}

static int s6e3fa9_disable(struct drm_panel *panel)
{
	struct s6e3fa9 *ctx = to_s6e3fa9(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);

	return dsi_ctx.accum_err;
}

static int s6e3fa9_unprepare(struct drm_panel *panel)
{
	struct s6e3fa9 *ctx = to_s6e3fa9(panel);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);

	return 0;
}

static const struct drm_display_mode s6e3fa9_mode = {
	.clock = (1080 + 20 + 20 + 20) * (2400 + 160 + 2 + 305) * 60 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 20,
	.hsync_end = 1080 + 20 + 20,
	.htotal = 1080 + 20 + 20 + 20,
	.vdisplay = 2400,
	.vsync_start = 2400 + 160,
	.vsync_end = 2400 + 160 + 2,
	.vtotal = 2400 + 160 + 2 + 305,
	.width_mm = 70,
	.height_mm = 155,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int s6e3fa9_get_modes(struct drm_panel *panel,
			     struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &s6e3fa9_mode);
}

static const struct drm_panel_funcs s6e3fa9_panel_funcs = {
	.prepare = s6e3fa9_prepare,
	.enable = s6e3fa9_enable,
	.disable = s6e3fa9_disable,
	.unprepare = s6e3fa9_unprepare,
	.get_modes = s6e3fa9_get_modes,
};

static int s6e3fa9_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);
	int ret;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return ret < 0 ? ret : 0;
}

static const struct backlight_ops s6e3fa9_bl_ops = {
	.update_status = s6e3fa9_bl_update_status,
};

static struct backlight_device *s6e3fa9_create_backlight(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 512,
		.max_brightness = 1023,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, dsi,
					      &s6e3fa9_bl_ops, &props);
}

static int s6e3fa9_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct s6e3fa9 *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct s6e3fa9, panel,
				   &s6e3fa9_panel_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->supplies[0].supply = "vddi";
	ctx->supplies[1].supply = "vddr";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_LPM;

	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = s6e3fa9_create_backlight(dsi);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to attach to DSI host\n");
	}

	return 0;
}

static void s6e3fa9_remove(struct mipi_dsi_device *dsi)
{
	struct s6e3fa9 *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to detach from DSI host: %d\n", ret);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id s6e3fa9_of_match[] = {
	{ .compatible = "samsung,s6e3fa9-amb667um06" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, s6e3fa9_of_match);

static struct mipi_dsi_driver s6e3fa9_driver = {
	.probe = s6e3fa9_probe,
	.remove = s6e3fa9_remove,
	.driver = {
		.name = "panel-samsung-s6e3fa9",
		.of_match_table = s6e3fa9_of_match,
	},
};
module_mipi_dsi_driver(s6e3fa9_driver);

MODULE_DESCRIPTION("DRM driver for Samsung S6E3FA9 Panel (AMB667UM06)");
MODULE_LICENSE("GPL");
