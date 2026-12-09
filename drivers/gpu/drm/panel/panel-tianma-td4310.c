// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tianma TD4310 5.99" 1080x2160 video mode panel of the Xiaomi Redmi
 * Note 5 Pro (whyred).
 *
 * Timings, init and power sequences come from the downstream mdss panel
 * description (dsi-panel-tianma-td4310-1080p-video.dtsi) of the
 * Xiaomi_Kernel_OpenSource whyred-o-oss tree.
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

/*
 * Stock 4.4 asks for 32 mA on the panel VDDIO rail before enabling it
 * (qcom,supply-enable-load = <32000>).  The RPM keeps a PM660 LDO in LPM
 * until the requested load reaches qcom,hpm-min-load (10 mA); without this
 * request the panel can trip the LDO over-current protection, which PM660
 * reports as GP_FAULT0 and turns the phone off.
 */
#define TD4310_VDDIO_ENABLE_LOAD_UA	32000
#define TD4310_VDDIO_DISABLE_LOAD_UA	80

struct td4310 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct regulator *vddio;
	struct gpio_desc *reset_gpio;
	bool prepared;
};

static inline struct td4310 *to_td4310(struct drm_panel *panel)
{
	return container_of(panel, struct td4310, panel);
}

static void td4310_reset(struct td4310 *ctx)
{
	/* qcom,mdss-dsi-reset-sequence = <1 1>, <0 5>, <1 35> */
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(35000, 38000);
}

static int td4310_on(struct td4310 *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct device *dev = &dsi->dev;
	int ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	ret = mipi_dsi_dcs_exit_sleep_mode(dsi);
	if (ret < 0) {
		dev_err(dev, "Failed to exit sleep mode: %d\n", ret);
		return ret;
	}
	msleep(70);

	/* Vendor power-on sequence */
	mipi_dsi_generic_write_seq(dsi, 0xb0, 0x04);
	mipi_dsi_generic_write_seq(dsi, 0xd6, 0x01);
	mipi_dsi_generic_write_seq(dsi, 0xea, 0x0a);

	ret = mipi_dsi_dcs_write(dsi, MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
				 (u8[]){ 0xff }, 1);
	if (ret < 0)
		return ret;

	ret = mipi_dsi_dcs_write(dsi, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				 (u8[]){ 0x2c }, 1);
	if (ret < 0)
		return ret;

	/* CABC off */
	mipi_dsi_generic_write_seq(dsi, 0xce,
				   0x55, 0x40, 0x56, 0x6e, 0x87, 0x95, 0xa0, 0xb0,
				   0xc0, 0xc2, 0xc9, 0xce, 0xdf, 0xe3, 0xe4, 0xec,
				   0xff, 0x04, 0x00, 0x00, 0x04, 0x46, 0x04, 0x69,
				   0x5a);

	ret = mipi_dsi_dcs_write(dsi, MIPI_DCS_WRITE_POWER_SAVE,
				 (u8[]){ 0x00 }, 1);
	if (ret < 0)
		return ret;

	ret = mipi_dsi_dcs_set_tear_on(dsi, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	if (ret < 0)
		return ret;

	ret = mipi_dsi_dcs_set_display_on(dsi);
	if (ret < 0) {
		dev_err(dev, "Failed to set display on: %d\n", ret);
		return ret;
	}
	msleep(20);

	return 0;
}

static int td4310_off(struct td4310 *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct device *dev = &dsi->dev;
	int ret;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	ret = mipi_dsi_dcs_set_display_off(dsi);
	if (ret < 0) {
		dev_err(dev, "Failed to set display off: %d\n", ret);
		return ret;
	}
	msleep(20);

	ret = mipi_dsi_dcs_enter_sleep_mode(dsi);
	if (ret < 0) {
		dev_err(dev, "Failed to enter sleep mode: %d\n", ret);
		return ret;
	}
	msleep(120);

	return 0;
}

static int td4310_prepare(struct drm_panel *panel)
{
	struct td4310 *ctx = to_td4310(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	if (ctx->prepared)
		return 0;

	/*
	 * The LCD bias (PM660L LAB/IBB) has no mainline driver yet: it stays
	 * on as the bootloader left it.
	 */
	ret = regulator_set_load(ctx->vddio, TD4310_VDDIO_ENABLE_LOAD_UA);
	if (ret < 0)
		dev_warn(dev, "Failed to set vddio load: %d\n", ret);
	else
		dev_info(dev, "vddio load set to %d uA\n",
			 TD4310_VDDIO_ENABLE_LOAD_UA);

	ret = regulator_enable(ctx->vddio);
	if (ret < 0) {
		dev_err(dev, "Failed to enable vddio: %d\n", ret);
		return ret;
	}
	usleep_range(2000, 3000);

	td4310_reset(ctx);

	ret = td4310_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		regulator_set_load(ctx->vddio, TD4310_VDDIO_DISABLE_LOAD_UA);
		regulator_disable(ctx->vddio);
		return ret;
	}

	/*
	 * Bring-up: light the panel as soon as it is prepared.  The WLED
	 * driver leaves the backlight at brightness 0 after probe, and the
	 * vendor QTI lights HAL does not know the mainline backlight device,
	 * so without this the screen stays dark even though the display
	 * pipeline is running.
	 */
	if (ctx->panel.backlight) {
		struct backlight_device *bl = ctx->panel.backlight;

		if (!bl->props.brightness)
			bl->props.brightness = bl->props.max_brightness / 2;
		backlight_enable(bl);
		backlight_update_status(bl);
	}

	ctx->prepared = true;
	return 0;
}

static int td4310_unprepare(struct drm_panel *panel)
{
	struct td4310 *ctx = to_td4310(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	if (!ctx->prepared)
		return 0;

	ret = td4310_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize panel: %d\n", ret);

	if (ctx->panel.backlight) {
		backlight_disable(ctx->panel.backlight);
		backlight_update_status(ctx->panel.backlight);
	}

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(15000, 16000);
	regulator_set_load(ctx->vddio, TD4310_VDDIO_DISABLE_LOAD_UA);
	regulator_disable(ctx->vddio);

	ctx->prepared = false;
	return 0;
}

static const struct drm_display_mode td4310_mode = {
	/* 1260 x 2203 x 60 Hz = 166546 kHz */
	.clock = (1080 + 108 + 12 + 60) * (2160 + 6 + 4 + 33) * 60 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 108,
	.hsync_end = 1080 + 108 + 12,
	.htotal = 1080 + 108 + 12 + 60,
	.vdisplay = 2160,
	.vsync_start = 2160 + 6,
	.vsync_end = 2160 + 6 + 4,
	.vtotal = 2160 + 6 + 4 + 33,
	.width_mm = 68,
	.height_mm = 136,
};

static int td4310_get_modes(struct drm_panel *panel,
			    struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &td4310_mode);
	if (!mode)
		return -ENOMEM;

	drm_mode_set_name(mode);

	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	connector->display_info.width_mm = mode->width_mm;
	connector->display_info.height_mm = mode->height_mm;
	drm_mode_probed_add(connector, mode);

	return 1;
}

static const struct drm_panel_funcs td4310_panel_funcs = {
	.prepare = td4310_prepare,
	.unprepare = td4310_unprepare,
	.get_modes = td4310_get_modes,
};

static int td4310_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct td4310 *ctx;
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->vddio = devm_regulator_get(dev, "vddio");
	if (IS_ERR(ctx->vddio))
		return dev_err_probe(dev, PTR_ERR(ctx->vddio),
				     "Failed to get vddio\n");

	/* The bootloader left the panel on: don't reset it before prepare */
	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS;

	drm_panel_init(&ctx->panel, dev, &td4310_panel_funcs,
		       DRM_MODE_CONNECTOR_DSI);

	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get backlight\n");

	/*
	 * The panel bridge must be prepared after the DSI host bridge is
	 * powered, otherwise every DCS write fails with -EINVAL.
	 */
	ctx->panel.prepare_prev_first = true;

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		dev_err(dev, "Failed to attach to DSI host: %d\n", ret);
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	return 0;
}

static void td4310_remove(struct mipi_dsi_device *dsi)
{
	struct td4310 *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to detach from DSI host: %d\n", ret);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id td4310_of_match[] = {
	{ .compatible = "xiaomi,whyred-panel-td4310" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, td4310_of_match);

static struct mipi_dsi_driver td4310_driver = {
	.probe = td4310_probe,
	.remove = td4310_remove,
	.driver = {
		.name = "panel-tianma-td4310",
		.of_match_table = td4310_of_match,
	},
};
module_mipi_dsi_driver(td4310_driver);

MODULE_DESCRIPTION("DRM driver for the Tianma TD4310 panel of the Xiaomi Redmi Note 5 Pro");
MODULE_LICENSE("GPL");
