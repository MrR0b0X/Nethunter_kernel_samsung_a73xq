// SPDX-License-Identifier: GPL-2.0-only
/*
 * BOE BF067XMM AMOLED panel with a Solomon Systech SW83109 controller.
 *
 * The packet data and timing come from Samsung A736BXXUAGYJ1.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/string.h>

#include <drm/display/drm_dsc.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>
#include <video/mipi_display.h>

#define BF067XMM_A73_PANEL "ss_dsi_panel_SW83109_BF067XMM_A73_FHD"
#define BF067XMM_NORMAL_BRIGHTNESS 0xbef

struct bf067xmm_cmd {
	u8 type;
	u8 delay_ms;
	u8 length;
	const u8 *data;
};

#define BF067XMM_CMD(_type, _delay, ...)				\
	{							\
		.type = (_type),				\
		.delay_ms = (_delay),				\
		.length = sizeof((const u8[]){ __VA_ARGS__ }),	\
		.data = (const u8[]){ __VA_ARGS__ },		\
	}

struct bf067xmm {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct drm_dsc_config dsc;
	struct gpio_desc *reset;
	struct regulator *vddi;
	struct regulator *vci;
	struct mutex lock;	/* Serializes panel power and brightness changes. */
	bool powered;
};

/* The stock panel selection can override the default from the device tree. */
static bool bf067xmm_other_panel;

static int __init bf067xmm_parse_panel(char *value)
{
	size_t len = strcspn(value, ":");

	if (str_has_prefix(value, "ss_dsi_panel_"))
		bf067xmm_other_panel = len != strlen(BF067XMM_A73_PANEL) ||
			strncmp(value, BF067XMM_A73_PANEL, len);

	return 1;
}
__setup("msm_drm.dsi_display0=", bf067xmm_parse_panel);

static const struct bf067xmm_cmd bf067xmm_on[] = {
	BF067XMM_CMD(MIPI_DSI_PICTURE_PARAMETER_SET, 0,
		     0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x09, 0x60,
		     0x04, 0x38, 0x00, 0x3c, 0x02, 0x1c, 0x02, 0x1c,
		     0x02, 0x00, 0x02, 0x0e, 0x00, 0x20, 0x05, 0xd2,
		     0x00, 0x07, 0x00, 0x0c, 0x01, 0xa1, 0x01, 0xb2,
		     0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00,
		     0x06, 0x0b, 0x0b, 0x33, 0x0e, 0x1c, 0x2a, 0x38,
		     0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7b,
		     0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40,
		     0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa, 0x19, 0xf8,
		     0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xb6,
		     0x2a, 0xf4, 0x2a, 0xf4, 0x4b, 0x34, 0x63, 0x74,
		     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa1),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xb3, 0x23, 0x22, 0x23, 0x22, 0x50, 0x4f, 0x23,
		     0x22, 0x10, 0x00, 0x0f, 0x00, 0x90, 0x09, 0x0f,
		     0x00, 0x10, 0x00, 0x0f, 0x00, 0x10, 0x00, 0x0f,
		     0x00, 0x3b, 0x3b, 0x3c, 0x3c, 0x5f, 0x5f, 0x78,
		     0x78, 0x10, 0x00, 0x0f, 0x00, 0x1e, 0x22, 0x14,
		     0x00, 0x0b, 0x00, 0x78),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xc1, 0xc0, 0x60, 0xb1, 0x3f, 0x1a, 0x99, 0x99,
		     0x00, 0x15, 0x00, 0x39, 0x07, 0x00, 0x80, 0x05,
		     0x0f, 0x02, 0x99, 0x99, 0x99, 0x00, 0x00, 0x00,
		     0x05, 0x05, 0x05, 0x01, 0x00, 0x00, 0x00, 0x40),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xca, 0x00, 0xa0, 0xf0, 0x00, 0x00, 0x00, 0x00,
		     0x00, 0x00, 0x00, 0x00, 0x60, 0x00, 0x01, 0x00),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb6, 0x01),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa2),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xb3, 0x00, 0x00, 0x2c, 0x66, 0x07, 0x33, 0x00,
		     0x10, 0x87, 0x33, 0x00, 0x00, 0x00, 0x00, 0x06,
		     0x00, 0x00, 0x10, 0x00, 0x00, 0x0f, 0x00, 0x00,
		     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		     0x00, 0x11, 0x15, 0x15, 0x00, 0x00, 0x00, 0x11,
		     0x38, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		     0x00, 0x00, 0x00, 0x00, 0x66, 0x22, 0x00, 0x00,
		     0x00, 0x00, 0x38, 0x40, 0x00, 0x00, 0x00, 0x00,
		     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xbb, 0x26, 0x1e, 0x0c, 0x20, 0x10, 0x20, 0x14,
		     0x20, 0x18, 0x20, 0x20, 0x18, 0x1c, 0x18, 0x1c,
		     0x18, 0x01, 0x21, 0x33, 0x32, 0x42, 0x30, 0x00,
		     0x00, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x00),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa6),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xf7, 0xac),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0xfc, 0x00, 0x00, 0x00, 0x81, 0x80, 0x8b, 0x44),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x2a, 0x00, 0x00, 0x04, 0x37),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x2b, 0x00, 0x00, 0x09, 0x5f),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0x30, 0x00, 0x00, 0x09, 0x5f, 0x00, 0x00, 0x00,
		     0x00, 0x00, 0x00, 0x00, 0x00),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x31, 0x00, 0x00, 0x04, 0x37),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x35, 0x00),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x4d, 0x19),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x3d, 0x00, 0x01),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x53, 0x00, 0x00),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0x55, 0x08, 0x00, 0x00, 0x00, 0x10, 0x00, 0x10,
		     0x00, 0x10, 0x00, 0x72, 0xd0, 0x1c, 0x70, 0xd0,
		     0xe1),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x68, 0x0b, 0x02),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x69, 0x00, 0x00, 0x00, 0x00),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE, 50, 0x11),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x53, 0x20, 0x00),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa3),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xb3, 0x20, 0xe2, 0x40, 0x00, 0x08, 0x06, 0x40,
		     0x00),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa4),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xb1, 0x07, 0xf4, 0xff, 0x3f, 0xff, 0x3f, 0x7f,
		     0x87, 0x20, 0x80, 0x68, 0x88, 0x68, 0x89, 0x89,
		     0x69, 0x2f, 0xff, 0x4f, 0xff, 0x6e, 0xee, 0xc8,
		     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		     0xff, 0x24, 0xff, 0xff, 0x04, 0x04, 0x00, 0x37,
		     0x09, 0x00, 0x5f, 0xc0, 0xc0, 0x20),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa1),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xf0, 0x32, 0x01, 0x1a, 0x01, 0x1b, 0x01, 0x0e,
		     0x01, 0x0f, 0x80, 0x95, 0x00, 0x00),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa7),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 8, 0xb1, 0xe0, 0x00),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x57, 0x03),
	BF067XMM_CMD(MIPI_DSI_DCS_LONG_WRITE, 42, 0x51, 0x0f, 0xff),
};

static const struct bf067xmm_cmd bf067xmm_enable[] = {
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE, 0, 0x29, 0x00),
};

static const struct bf067xmm_cmd bf067xmm_off[] = {
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE, 0, 0x28, 0x00),
	BF067XMM_CMD(MIPI_DSI_DCS_SHORT_WRITE, 120, 0x10, 0x00),
};

static const struct drm_display_mode bf067xmm_mode = {
	.clock = (1080 + 60 + 4 + 60) * (2400 + 40 + 4 + 20) * 120 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 60,
	.hsync_end = 1080 + 60 + 4,
	.htotal = 1080 + 60 + 4 + 60,
	.vdisplay = 2400,
	.vsync_start = 2400 + 40,
	.vsync_end = 2400 + 40 + 4,
	.vtotal = 2400 + 40 + 4 + 20,
	.width_mm = 70,
	.height_mm = 155,
};

static int bf067xmm_send(struct bf067xmm *ctx, const struct bf067xmm_cmd *commands,
			size_t count)
{
	struct mipi_dsi_msg msg = { .channel = ctx->dsi->channel };
	ssize_t ret;
	size_t i;

	for (i = 0; i < count; i++) {
		const struct bf067xmm_cmd *cmd = &commands[i];

		msg.type = cmd->type;
		msg.tx_len = cmd->length;
		msg.tx_buf = cmd->data;
		ret = mipi_dsi_device_transfer(ctx->dsi, &msg);
		if (ret < 0)
			return dev_err_probe(&ctx->dsi->dev, ret,
					     "DSI command %zu failed\n", i);

		if (cmd->delay_ms)
			msleep(cmd->delay_ms);
	}

	return 0;
}

static void bf067xmm_power_off(struct bf067xmm *ctx)
{
	ctx->powered = false;
	gpiod_set_value_cansleep(ctx->reset, 1);
	regulator_disable(ctx->vci);
	usleep_range(1000, 2000);
	regulator_disable(ctx->vddi);
}

static int bf067xmm_prepare(struct drm_panel *panel)
{
	struct bf067xmm *ctx = container_of(panel, struct bf067xmm, panel);
	int ret;

	mutex_lock(&ctx->lock);

	ret = regulator_enable(ctx->vddi);
	if (ret)
		goto unlock;

	ret = regulator_enable(ctx->vci);
	if (ret) {
		regulator_disable(ctx->vddi);
		goto unlock;
	}

	gpiod_set_value_cansleep(ctx->reset, 1);
	fsleep(10000);
	gpiod_set_value_cansleep(ctx->reset, 0);
	fsleep(10000);

	ret = bf067xmm_send(ctx, bf067xmm_on, ARRAY_SIZE(bf067xmm_on));
	if (ret)
		bf067xmm_power_off(ctx);
	else
		ctx->powered = true;

unlock:
	mutex_unlock(&ctx->lock);
	return ret;
}

static int bf067xmm_enable_panel(struct drm_panel *panel)
{
	struct bf067xmm *ctx = container_of(panel, struct bf067xmm, panel);
	int ret;

	mutex_lock(&ctx->lock);
	ret = mipi_dsi_dcs_set_display_brightness_large(ctx->dsi,
				READ_ONCE(panel->backlight->props.brightness));
	if (!ret)
		ret = bf067xmm_send(ctx, bf067xmm_enable, ARRAY_SIZE(bf067xmm_enable));
	mutex_unlock(&ctx->lock);

	return ret;
}

static int bf067xmm_disable_panel(struct drm_panel *panel)
{
	struct bf067xmm *ctx = container_of(panel, struct bf067xmm, panel);
	int ret;

	mutex_lock(&ctx->lock);
	ret = bf067xmm_send(ctx, bf067xmm_off, ARRAY_SIZE(bf067xmm_off));
	mutex_unlock(&ctx->lock);

	return ret;
}

static int bf067xmm_unprepare(struct drm_panel *panel)
{
	struct bf067xmm *ctx = container_of(panel, struct bf067xmm, panel);

	mutex_lock(&ctx->lock);
	bf067xmm_power_off(ctx);
	mutex_unlock(&ctx->lock);

	return 0;
}

static int bf067xmm_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &bf067xmm_mode);
}

static const struct drm_panel_funcs bf067xmm_panel_funcs = {
	.prepare = bf067xmm_prepare,
	.enable = bf067xmm_enable_panel,
	.disable = bf067xmm_disable_panel,
	.unprepare = bf067xmm_unprepare,
	.get_modes = bf067xmm_get_modes,
};

static int bf067xmm_update_brightness(struct backlight_device *backlight)
{
	struct bf067xmm *ctx = bl_get_data(backlight);
	int ret = 0;

	mutex_lock(&ctx->lock);
	if (ctx->powered)
		ret = mipi_dsi_dcs_set_display_brightness_large(ctx->dsi,
					backlight_get_brightness(backlight));
	mutex_unlock(&ctx->lock);

	return ret;
}

static const struct backlight_ops bf067xmm_backlight_ops = {
	.update_status = bf067xmm_update_brightness,
};

static int bf067xmm_probe(struct mipi_dsi_device *dsi)
{
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = BF067XMM_NORMAL_BRIGHTNESS,
		.max_brightness = BF067XMM_NORMAL_BRIGHTNESS,
	};
	struct device *dev = &dsi->dev;
	struct bf067xmm *ctx;
	int ret;

	if (bf067xmm_other_panel)
		return dev_err_probe(dev, -ENODEV, "bootloader selected a different panel\n");

	ctx = devm_drm_panel_alloc(dev, struct bf067xmm, panel,
				   &bf067xmm_panel_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->dsi = dsi;
	ret = devm_mutex_init(dev, &ctx->lock);
	if (ret)
		return ret;

	ctx->vddi = devm_regulator_get(dev, "vddi");
	if (IS_ERR(ctx->vddi))
		return dev_err_probe(dev, PTR_ERR(ctx->vddi), "failed to get VDDI\n");

	ctx->vci = devm_regulator_get(dev, "vci");
	if (IS_ERR(ctx->vci))
		return dev_err_probe(dev, PTR_ERR(ctx->vci), "failed to get VCI\n");

	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset), "failed to get reset GPIO\n");

	ctx->panel.backlight = devm_backlight_device_register(dev, dev_name(dev), dev, ctx,
								 &bf067xmm_backlight_ops, &props);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "failed to register backlight\n");

	ctx->dsc = (struct drm_dsc_config) {
		.dsc_version_major = 1,
		.dsc_version_minor = 1,
		.slice_height = 60,
		.slice_width = 540,
		.slice_count = 2,
		.bits_per_component = 8,
		.bits_per_pixel = 8 << 4,
		.block_pred_enable = true,
	};

	dsi->dsc = &ctx->dsc;
	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT;
	dsi->hs_rate = 1125000000;

	mipi_dsi_set_drvdata(dsi, ctx);
	ctx->panel.prepare_prev_first = true;
	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "failed to attach panel\n");
	}

	return 0;
}

static void bf067xmm_remove(struct mipi_dsi_device *dsi)
{
	struct bf067xmm *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id bf067xmm_of_match[] = {
	{ .compatible = "boe,bf067xmm-a73" },
	{ }
};
MODULE_DEVICE_TABLE(of, bf067xmm_of_match);

static struct mipi_dsi_driver bf067xmm_driver = {
	.probe = bf067xmm_probe,
	.remove = bf067xmm_remove,
	.driver = {
		.name = "panel-boe-bf067xmm",
		.of_match_table = bf067xmm_of_match,
	},
};
module_mipi_dsi_driver(bf067xmm_driver);

MODULE_DESCRIPTION("BOE BF067XMM AMOLED panel driver");
MODULE_LICENSE("GPL");
