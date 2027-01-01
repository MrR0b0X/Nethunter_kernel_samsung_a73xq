// SPDX-License-Identifier: GPL-2.0-only
/*
 * Factory AMOLED panels for Samsung SM7325 phones.
 *
 * Packet data and timings come from the Samsung OSRC trees.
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

struct sm7325_panel_cmd {
	u8 type;
	u8 delay_ms;
	u8 length;
	const u8 *data;
};

struct sm7325_panel_sequence {
	const struct sm7325_panel_cmd *commands;
	size_t count;
	bool low_power;
};

#define SM7325_PANEL_SEQ(_table) { .commands = (_table), .count = ARRAY_SIZE(_table) }
#define SM7325_PANEL_SEQ_LP(_table)					\
	{ .commands = (_table), .count = ARRAY_SIZE(_table), .low_power = true }

struct sm7325_panel_desc {
	const char *boot_name;
	const struct drm_display_mode *mode;
	struct sm7325_panel_sequence on;
	struct sm7325_panel_sequence enable;
	struct sm7325_panel_sequence off;
	const char *first_supply;
	const char *second_supply;
	u16 max_brightness;
	u8 slice_height;
	u16 poweron_delay_us;
	u16 poweroff_delay_us;
	u16 reset_assert_us;
	u16 reset_release_us;
	unsigned long hs_rate;
	bool all_slices_per_packet;
};

#define SM7325_PANEL_CMD(_type, _delay, ...)				\
	{							\
		.type = (_type),				\
		.delay_ms = (_delay),				\
		.length = sizeof((const u8[]){ __VA_ARGS__ }),	\
		.data = (const u8[]){ __VA_ARGS__ },		\
	}

struct sm7325_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	const struct sm7325_panel_desc *desc;
	struct drm_dsc_config dsc;
	struct gpio_desc *reset;
	struct regulator *first_supply;
	struct regulator *second_supply;
	struct mutex lock;	/* Serializes panel power and brightness changes. */
	bool powered;
};

/* The stock panel selection can override the default from the device tree. */
static char sm7325_boot_panel[64] __ro_after_init;

static int __init sm7325_panel_parse_panel(char *value)
{
	size_t len = strcspn(value, ":");

	if (str_has_prefix(value, "ss_dsi_panel_") || str_has_prefix(value, "A73_"))
		strscpy(sm7325_boot_panel, value,
			min(len + 1, sizeof(sm7325_boot_panel)));

	return 1;
}
__setup("msm_drm.dsi_display0=", sm7325_panel_parse_panel);

static const struct sm7325_panel_cmd bf067xmm_on[] = {
	SM7325_PANEL_CMD(MIPI_DSI_PICTURE_PARAMETER_SET, 0,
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
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa1),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xb3, 0x23, 0x22, 0x23, 0x22, 0x50, 0x4f, 0x23,
		     0x22, 0x10, 0x00, 0x0f, 0x00, 0x90, 0x09, 0x0f,
		     0x00, 0x10, 0x00, 0x0f, 0x00, 0x10, 0x00, 0x0f,
		     0x00, 0x3b, 0x3b, 0x3c, 0x3c, 0x5f, 0x5f, 0x78,
		     0x78, 0x10, 0x00, 0x0f, 0x00, 0x1e, 0x22, 0x14,
		     0x00, 0x0b, 0x00, 0x78),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xc1, 0xc0, 0x60, 0xb1, 0x3f, 0x1a, 0x99, 0x99,
		     0x00, 0x15, 0x00, 0x39, 0x07, 0x00, 0x80, 0x05,
		     0x0f, 0x02, 0x99, 0x99, 0x99, 0x00, 0x00, 0x00,
		     0x05, 0x05, 0x05, 0x01, 0x00, 0x00, 0x00, 0x40),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xca, 0x00, 0xa0, 0xf0, 0x00, 0x00, 0x00, 0x00,
		     0x00, 0x00, 0x00, 0x00, 0x60, 0x00, 0x01, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb6, 0x01),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa2),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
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
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xbb, 0x26, 0x1e, 0x0c, 0x20, 0x10, 0x20, 0x14,
		     0x20, 0x18, 0x20, 0x20, 0x18, 0x1c, 0x18, 0x1c,
		     0x18, 0x01, 0x21, 0x33, 0x32, 0x42, 0x30, 0x00,
		     0x00, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa6),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xf7, 0xac),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0xfc, 0x00, 0x00, 0x00, 0x81, 0x80, 0x8b, 0x44),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x2a, 0x00, 0x00, 0x04, 0x37),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x2b, 0x00, 0x00, 0x09, 0x5f),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0x30, 0x00, 0x00, 0x09, 0x5f, 0x00, 0x00, 0x00,
		     0x00, 0x00, 0x00, 0x00, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x31, 0x00, 0x00, 0x04, 0x37),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x35, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x4d, 0x19),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x3d, 0x00, 0x01),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x53, 0x00, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0x55, 0x08, 0x00, 0x00, 0x00, 0x10, 0x00, 0x10,
		     0x00, 0x10, 0x00, 0x72, 0xd0, 0x1c, 0x70, 0xd0,
		     0xe1),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x68, 0x0b, 0x02),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x69, 0x00, 0x00, 0x00, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 50, 0x11),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x53, 0x20, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa3),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xb3, 0x20, 0xe2, 0x40, 0x00, 0x08, 0x06, 0x40,
		     0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa4),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xb1, 0x07, 0xf4, 0xff, 0x3f, 0xff, 0x3f, 0x7f,
		     0x87, 0x20, 0x80, 0x68, 0x88, 0x68, 0x89, 0x89,
		     0x69, 0x2f, 0xff, 0x4f, 0xff, 0x6e, 0xee, 0xc8,
		     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		     0xff, 0x24, 0xff, 0xff, 0x04, 0x04, 0x00, 0x37,
		     0x09, 0x00, 0x5f, 0xc0, 0xc0, 0x20),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa1),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
		     0xf0, 0x32, 0x01, 0x1a, 0x01, 0x1b, 0x01, 0x0e,
		     0x01, 0x0f, 0x80, 0x95, 0x00, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa7),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 8, 0xb1, 0xe0, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x57, 0x03),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 42, 0x51, 0x0f, 0xff),
};

static const struct sm7325_panel_cmd bf067xmm_enable[] = {
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 0, 0x29, 0x00),
};

static const struct sm7325_panel_cmd bf067xmm_off[] = {
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 0, 0x28, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 120, 0x10, 0x00),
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

static const struct sm7325_panel_desc bf067xmm_desc = {
	.boot_name = "ss_dsi_panel_SW83109_BF067XMM_A73_FHD",
	.mode = &bf067xmm_mode,
	.on = SM7325_PANEL_SEQ(bf067xmm_on),
	.enable = SM7325_PANEL_SEQ(bf067xmm_enable),
	.off = SM7325_PANEL_SEQ(bf067xmm_off),
	.first_supply = "vddi",
	.second_supply = "vci",
	.max_brightness = 0xbef,
	.slice_height = 60,
	.poweroff_delay_us = 1000,
	.reset_assert_us = 10000,
	.reset_release_us = 10000,
	.hs_rate = 1125000000,
	.all_slices_per_packet = true,
};

static const struct sm7325_panel_cmd ams646yd01_on[] = {
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 30, 0x11, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
			0xf2, 0x00, 0x05, 0x0e, 0x58, 0x54, 0x01, 0x0c,
			0x00, 0x04, 0x26, 0xe4, 0x2f, 0xb0, 0x0c, 0x09,
			0x74, 0x26, 0xe4, 0x0c, 0x00, 0x04, 0x10, 0x00,
			0x10, 0x26, 0xa8, 0x10, 0x00, 0x10, 0x10, 0x34,
			0x10, 0x00, 0x40, 0x30, 0xc8, 0x00, 0xc8, 0x00,
			0x00, 0xce),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x35, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x2a, 0x00, 0x00, 0x04, 0x37),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x2b, 0x00, 0x00, 0x09, 0x5f),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xe5, 0x15),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xed, 0x44, 0x4c, 0x20),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x00, 0x04, 0xf2),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf2, 0x54),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xcc, 0x5c, 0x51),
	SM7325_PANEL_CMD(MIPI_DSI_COMPRESSION_MODE, 0, 0x01),
	SM7325_PANEL_CMD(MIPI_DSI_PICTURE_PARAMETER_SET, 0,
			0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x09, 0x60,
			0x04, 0x38, 0x00, 0x28, 0x02, 0x1c, 0x02, 0x1c,
			0x02, 0x00, 0x02, 0x0e, 0x00, 0x20, 0x03, 0xdd,
			0x00, 0x07, 0x00, 0x0c, 0x02, 0x77, 0x02, 0x8b,
			0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00,
			0x06, 0x0b, 0x0b, 0x33, 0x0e, 0x1c, 0x2a, 0x38,
			0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7b,
			0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40,
			0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa, 0x19, 0xf8,
			0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xf6,
			0x2b, 0x34, 0x2b, 0x74, 0x3b, 0x74, 0x63, 0xf4,
			0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x00, 0x27, 0xf2),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf2, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x00, 0x2e, 0xf2),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf2, 0x55),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x00, 0x92, 0x63),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x63, 0x08),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf7, 0x0f),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 90, 0xf0, 0xa5, 0xa5),
};

static const struct sm7325_panel_cmd ams646yd01_enable[] = {
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x9f, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 0, 0x29, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x9f, 0x5a, 0x5a),
};

static const struct sm7325_panel_cmd ams646yd01_off[] = {
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x9f, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 20, 0x28, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 120, 0x10, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x9f, 0x5a, 0x5a),
};

static const struct drm_display_mode ams646yd01_mode = {
	.clock = (1080 + 80 + 84 + 88) * (2400 + 15 + 2 + 2) * 120 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 80,
	.hsync_end = 1080 + 80 + 84,
	.htotal = 1080 + 80 + 84 + 88,
	.vdisplay = 2400,
	.vsync_start = 2400 + 15,
	.vsync_end = 2400 + 15 + 2,
	.vtotal = 2400 + 15 + 2 + 2,
	.width_mm = 67,
	.height_mm = 150,
};

static const struct sm7325_panel_desc ams646yd01_desc = {
	.boot_name = "ss_dsi_panel_S6E3FC3_AMS646YD01_LO_FHD",
	.mode = &ams646yd01_mode,
	.on = SM7325_PANEL_SEQ(ams646yd01_on),
	.enable = SM7325_PANEL_SEQ(ams646yd01_enable),
	.off = SM7325_PANEL_SEQ(ams646yd01_off),
	.first_supply = "vci",
	.second_supply = "vddi",
	.max_brightness = 0x3ff,
	.slice_height = 40,
	.poweroff_delay_us = 2000,
	.reset_assert_us = 10000,
	.reset_release_us = 10000,
	.hs_rate = 1125000000,
};

static const struct sm7325_panel_cmd bf067xmm_m52_on[] = {
	SM7325_PANEL_CMD(MIPI_DSI_PICTURE_PARAMETER_SET, 0,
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
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa1),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb6, 0x01),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa2),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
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
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
			0xbb, 0x26, 0x1e, 0x0c, 0x20, 0x10, 0x20, 0x14,
			0x20, 0x18, 0x20, 0x20, 0x18, 0x1c, 0x18, 0x1c,
			0x18, 0x01, 0x21, 0x33, 0x32, 0x42, 0x30, 0x00,
			0x00, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa6),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0xf7, 0xac),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0xfc, 0x00, 0x00, 0x00, 0x81, 0x80, 0x8b, 0x44),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x2a, 0x00, 0x00, 0x04, 0x37),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x2b, 0x00, 0x00, 0x09, 0x5f),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
			0x30, 0x00, 0x00, 0x09, 0x5f, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x31, 0x00, 0x00, 0x04, 0x37),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x35, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x4d, 0x19),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x3d, 0x00, 0x01),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x53, 0x00, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
			0x55, 0x08, 0x00, 0x00, 0x00, 0x10, 0x00, 0x10,
			0x00, 0x10, 0x00, 0x72, 0xd0, 0x1c, 0x70, 0xd0,
			0xe1),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x68, 0x0b, 0x02),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x69, 0x00, 0x00, 0x00, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 50, 0x11),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x53, 0x20, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa3),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
			0xb3, 0x20, 0xe2, 0x40, 0x00, 0x08, 0x06, 0x40,
			0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa4),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
			0xb1, 0x07, 0xf4, 0xff, 0x3f, 0xff, 0x3f, 0x7f,
			0x87, 0x20, 0x80, 0x68, 0x88, 0x68, 0x89, 0x89,
			0x69, 0x2f, 0xff, 0x4f, 0xff, 0x6e, 0xee, 0xc8,
			0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
			0xff, 0x24, 0xff, 0xff, 0x04, 0x04, 0x00, 0x37,
			0x09, 0x00, 0x5f, 0xc0, 0xc0, 0x20),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa1),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
			0xf0, 0x32, 0x01, 0x1a, 0x01, 0x1b, 0x01, 0x0e,
			0x01, 0x0f, 0x80, 0x95, 0x00, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa7),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0xb1, 0xe0, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x57, 0x03),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x51, 0x0f, 0xff),
};

static const struct sm7325_panel_cmd bf067xmm_m52_enable[] = {
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 50, 0x29, 0x00),
};

static const struct sm7325_panel_desc bf067xmm_m52_desc = {
	.boot_name = "ss_dsi_panel_SW83109_BF067XMM_FHD",
	.mode = &bf067xmm_mode,
	.on = SM7325_PANEL_SEQ(bf067xmm_m52_on),
	.enable = SM7325_PANEL_SEQ(bf067xmm_m52_enable),
	.off = SM7325_PANEL_SEQ(bf067xmm_off),
	.first_supply = "vddi",
	.second_supply = "vci",
	.max_brightness = 0xbef,
	.slice_height = 60,
	.poweroff_delay_us = 1000,
	.reset_assert_us = 10000,
	.reset_release_us = 10000,
	.hs_rate = 1125000000,
	.all_slices_per_packet = true,
};

static const struct sm7325_panel_cmd amb667an01_m52_on[] = {
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x9f, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xfc, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_COMPRESSION_MODE, 0, 0x01),
	SM7325_PANEL_CMD(MIPI_DSI_PICTURE_PARAMETER_SET, 10,
			0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x09, 0x60,
			0x04, 0x38, 0x00, 0x28, 0x02, 0x1c, 0x02, 0x1c,
			0x02, 0x00, 0x02, 0x0e, 0x00, 0x20, 0x03, 0xdd,
			0x00, 0x07, 0x00, 0x0c, 0x02, 0x77, 0x02, 0x8b,
			0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00,
			0x06, 0x0b, 0x0b, 0x33, 0x0e, 0x1c, 0x2a, 0x38,
			0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7b,
			0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40,
			0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa, 0x19, 0xf8,
			0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xf6,
			0x2b, 0x34, 0x2b, 0x74, 0x3b, 0x74, 0x6b, 0xf4,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0xa9, 0x96),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
			0x96, 0x04, 0xfd, 0x20, 0x00, 0x00, 0x50, 0x55),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x97, 0x0a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x28, 0x98),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x98, 0x00, 0x51, 0x00, 0x61, 0x55),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x73, 0x91),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x91, 0x01, 0x7f),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 20, 0x11),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x0b, 0xf2),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf2, 0x00, 0x10),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 55, 0xfc, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x0b, 0xf2),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf2, 0x09, 0x90),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x0c, 0xef),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xef, 0x46),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x35, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xed, 0x06, 0x4c),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
			0xb9, 0x00, 0xc0, 0x81, 0x09, 0x00, 0x00, 0x00,
			0x11, 0x03),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x3c, 0x91),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x91, 0x02),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x0b, 0xb1),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb1, 0x08),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x53, 0xb5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb5, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x54, 0xb5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb5, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x57, 0xb5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb5, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x60, 0x20),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x06, 0xf3),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf3, 0xc0),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x18, 0xf6),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf6, 0x01),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x53, 0x20),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x02, 0xb5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb5, 0x56),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x0b, 0xb1),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb1, 0x08),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x0b, 0x92),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x92, 0x6d),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb5, 0x19),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x51, 0x07, 0xff),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf7, 0x0f),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x9f, 0x5a, 0x5a),
};

static const struct sm7325_panel_cmd amb667an01_m52_enable[] = {
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x9f, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 0, 0x29),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x9f, 0x5a, 0x5a),
};

static const struct sm7325_panel_cmd amb667an01_m52_off[] = {
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x9f, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 0, 0x28),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x9f, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x9f, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 0, 0x10),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 120, 0x9f, 0x5a, 0x5a),
};

static const struct sm7325_panel_cmd amb667um36_on[] = {
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 120, 0x11, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x35, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x2a, 0x00, 0x00, 0x04, 0x37),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x2b, 0x00, 0x00, 0x09, 0x5f),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xfc, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xe5, 0x13),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xed, 0x00, 0x4c, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xfc, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x04, 0xb6),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb6, 0x08),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x53, 0x20),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb5, 0x19, 0x8d, 0x10),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x51, 0x03, 0xff),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
			0xb9, 0x00, 0x80, 0xe8, 0x09, 0x00, 0x00, 0x00,
			0x11, 0x03),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
};

static const struct sm7325_panel_cmd amb667um36_off[] = {
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 20, 0x28, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 0, 0x10, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x05),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf4, 0x01),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 120, 0xf0, 0xa5, 0xa5),
};

static const struct drm_display_mode amb667an01_mode = {
	.clock = (1080 + 60 + 4 + 60) * (2400 + 40 + 4 + 20) * 120 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 60,
	.hsync_end = 1080 + 60 + 4,
	.htotal = 1080 + 60 + 4 + 60,
	.vdisplay = 2400,
	.vsync_start = 2400 + 40,
	.vsync_end = 2400 + 40 + 4,
	.vtotal = 2400 + 40 + 4 + 20,
	.width_mm = 69,
	.height_mm = 154,
};

static const struct sm7325_panel_desc amb667an01_m52_desc = {
	.boot_name = "ss_dsi_panel_S6E3HAB_AMB667AN01_FHD",
	.mode = &amb667an01_mode,
	.on = SM7325_PANEL_SEQ_LP(amb667an01_m52_on),
	.enable = SM7325_PANEL_SEQ(amb667an01_m52_enable),
	.off = SM7325_PANEL_SEQ(amb667an01_m52_off),
	.first_supply = "vci",
	.second_supply = "vddi",
	.max_brightness = 0x7ff,
	.slice_height = 40,
	.poweron_delay_us = 15000,
	.reset_release_us = 5000,
	.hs_rate = 1125000000,
	.all_slices_per_packet = true,
};

static const struct drm_display_mode amb667um36_mode = {
	.clock = (1080 + 91 + 88 + 92) * (2400 + 16 + 2 + 2) * 60 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 91,
	.hsync_end = 1080 + 91 + 88,
	.htotal = 1080 + 91 + 88 + 92,
	.vdisplay = 2400,
	.vsync_start = 2400 + 16,
	.vsync_end = 2400 + 16 + 2,
	.vtotal = 2400 + 16 + 2 + 2,
	.width_mm = 70,
	.height_mm = 155,
};

static const struct sm7325_panel_desc amb667um36_desc = {
	.boot_name = "ss_dsi_panel_S6E3FA9_AMB667UM36_FHD",
	.mode = &amb667um36_mode,
	.on = SM7325_PANEL_SEQ_LP(amb667um36_on),
	.enable = SM7325_PANEL_SEQ(bf067xmm_enable),
	.off = SM7325_PANEL_SEQ(amb667um36_off),
	.first_supply = "vci",
	.second_supply = "vddi",
	.max_brightness = 0x3ff,
	.reset_assert_us = 10000,
	.reset_release_us = 10000,
	.hs_rate = 1176500000,
};

static const struct sm7325_panel_cmd wm6676z21_on[] = {
	SM7325_PANEL_CMD(MIPI_DSI_PICTURE_PARAMETER_SET, 0,
			0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x09, 0x60,
			0x04, 0x38, 0x00, 0x3c, 0x02, 0x1c, 0x02, 0x1c,
			0x02, 0x00, 0x02, 0x0e, 0x00, 0x20, 0x05, 0xd2,
			0x00, 0x07, 0x00, 0x0c, 0x01, 0xa1, 0x01, 0xb2,
			0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00,
			0x06, 0x0b, 0x0b, 0x33, 0x0e, 0x1c, 0x2a, 0x38,
			0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7b,
			0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40,
			0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa, 0x19, 0xf8,
			0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xf6,
			0x2b, 0x34, 0x2b, 0x74, 0x3b, 0x74, 0x6b, 0xf4,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa1),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0xb6, 0x01),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa1),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
			0xb3, 0x22, 0x21, 0x22, 0x21, 0x4f, 0x4e, 0x22,
			0x21, 0x26, 0x00, 0x09, 0x00, 0xb6, 0x09, 0x09,
			0x00, 0x26, 0x00, 0x09, 0x00, 0x26, 0x00, 0x09,
			0x00, 0x3b, 0x3b, 0x3c, 0x3c, 0x5f, 0x5f, 0x78,
			0x78, 0x26, 0x00, 0x09, 0x00, 0x1e, 0x21, 0x2a,
			0x00, 0x05, 0x00, 0x78),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa1),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
			0xc1, 0xc0, 0x60, 0xb1, 0x3f, 0x1a, 0x99, 0x99,
			0x00, 0x15, 0x00, 0x39, 0x07, 0x00, 0x00, 0x01,
			0x01, 0x02, 0x99, 0x99, 0x99, 0x00, 0x00, 0x00,
			0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x40),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa1),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
			0xca, 0x00, 0xa0, 0xf0, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x60, 0x00, 0x01, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa6),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0xf7, 0xac),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x2a, 0x00, 0x00, 0x04, 0x37),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x2b, 0x00, 0x00, 0x09, 0x5f),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
			0x30, 0x00, 0x00, 0x09, 0x5f, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x31, 0x00, 0x00, 0x04, 0x37),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x35, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x3d, 0x00, 0x01),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x4d, 0x19),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
			0x55, 0x08, 0x00, 0x00, 0x00, 0x10, 0x00, 0x10,
			0x00, 0x10, 0x00, 0x72, 0xd0, 0x1c, 0x70, 0xd0,
			0xe1),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x68, 0x0b, 0x02),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x69, 0x00, 0x00, 0x00, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 50, 0x11),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa3),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0,
			0xb3, 0x20, 0xe2, 0x40, 0x00, 0x08, 0x06, 0x40,
			0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa7),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 8, 0xb1, 0xe0, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0x53, 0x20, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xca),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0x57, 0x03),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE_PARAM, 0, 0xb0, 0xa6),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 0, 0xfc, 0x04, 0x00, 0x00, 0x80, 0x81, 0x8b, 0x44),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_LONG_WRITE, 42, 0x51, 0x0f, 0xff),
};

static const struct sm7325_panel_cmd amb667an01_a73_on[] = {
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x9f, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xfc, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_COMPRESSION_MODE, 0, 0x01),
	SM7325_PANEL_CMD(MIPI_DSI_PICTURE_PARAMETER_SET, 10,
			0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x09, 0x60,
			0x04, 0x38, 0x00, 0x28, 0x02, 0x1c, 0x02, 0x1c,
			0x02, 0x00, 0x02, 0x0e, 0x00, 0x20, 0x03, 0xdd,
			0x00, 0x07, 0x00, 0x0c, 0x02, 0x77, 0x02, 0x8b,
			0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00,
			0x06, 0x0b, 0x0b, 0x33, 0x0e, 0x1c, 0x2a, 0x38,
			0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7b,
			0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40,
			0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa, 0x19, 0xf8,
			0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xf6,
			0x2b, 0x34, 0x2b, 0x74, 0x3b, 0x74, 0x6b, 0xf4,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0xa9, 0x96),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
			0x96, 0x04, 0xfd, 0x20, 0x00, 0x00, 0x50, 0x55),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x97, 0x0a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x28, 0x98),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x98, 0x00, 0x51, 0x00, 0x61, 0x55),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x73, 0x91),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x91, 0x01, 0x7f),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 20, 0x11),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x0b, 0xf2),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf2, 0x00, 0x10),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 55, 0xfc, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x0b, 0xf2),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf2, 0x09, 0x90),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x0c, 0xef),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xef, 0x46),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x35, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xed, 0x06, 0x4c),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
			0xb9, 0x00, 0xc0, 0x81, 0x09, 0x00, 0x00, 0x00,
			0x11, 0x03),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x56, 0xf2),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf2, 0x06),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x3c, 0x91),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x91, 0x02),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x0b, 0xb1),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb1, 0x08),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x53, 0xb5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb5, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x54, 0xb5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb5, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x57, 0xb5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb5, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x60, 0x20),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x0b, 0xf2),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf2, 0x09, 0x90),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x06, 0xf3),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf3, 0xc0),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x18, 0xf6),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf6, 0x01),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x53, 0x20),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x02, 0xb5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb5, 0x56),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x0b, 0xb1),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb1, 0x08),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x0b, 0x92),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x92, 0x6d),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb5, 0x19),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x51, 0x07, 0xff),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf7, 0x0f),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x9f, 0x5a, 0x5a),
};

static const struct sm7325_panel_desc wm6676z21_desc = {
	.boot_name = "ss_dsi_panel_SW83109_WM6676Z21_FHD",
	.mode = &bf067xmm_mode,
	.on = SM7325_PANEL_SEQ(wm6676z21_on),
	.enable = SM7325_PANEL_SEQ(bf067xmm_enable),
	.off = SM7325_PANEL_SEQ(bf067xmm_off),
	.first_supply = "vddi",
	.second_supply = "vci",
	.max_brightness = 0xbef,
	.slice_height = 60,
	.poweroff_delay_us = 1000,
	.reset_assert_us = 10000,
	.reset_release_us = 10000,
	.hs_rate = 1125000000,
	.all_slices_per_packet = true,
};

static const struct sm7325_panel_desc amb667an01_a73_desc = {
	.boot_name = "ss_dsi_panel_S6E3HAB_AMB667AN01_A73_FHD",
	.mode = &amb667an01_mode,
	.on = SM7325_PANEL_SEQ_LP(amb667an01_a73_on),
	.enable = SM7325_PANEL_SEQ(amb667an01_m52_enable),
	.off = SM7325_PANEL_SEQ(amb667an01_m52_off),
	.first_supply = "vci",
	.second_supply = "vddi",
	.max_brightness = 0x7ff,
	.slice_height = 40,
	.poweron_delay_us = 15000,
	.reset_release_us = 5000,
	.hs_rate = 1125000000,
	.all_slices_per_packet = true,
};

static const struct sm7325_panel_cmd amb667bv01_on[] = {
	SM7325_PANEL_CMD(MIPI_DSI_DCS_SHORT_WRITE, 30, 0x11, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
			0xf2, 0x00, 0x05, 0x0e, 0x58, 0x57, 0x01, 0x0c,
			0x00, 0x04, 0x27, 0x18, 0x27, 0x18, 0x0c, 0x09,
			0x74, 0x27, 0x18, 0x0c, 0x00, 0x04, 0x10, 0x00,
			0x10, 0x26, 0xa8, 0x10, 0x00, 0x10, 0x10, 0x34,
			0x10, 0x00, 0x40, 0x30, 0xc8, 0x00, 0xc8, 0x00,
			0x00, 0xce),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf7, 0x0f),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x35, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x2a, 0x00, 0x00, 0x04, 0x37),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0x2b, 0x00, 0x00, 0x09, 0x5f),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xe5, 0x15),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xed, 0x04, 0x4c, 0x20),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x00, 0x04, 0xf2),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf2, 0x57),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x00, 0x0d, 0xb9),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb9, 0xb1, 0x01),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x00, 0x26, 0xf2),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf2, 0x06),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x03, 0xb3, 0x65),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0,
			0x65, 0x55, 0x00, 0xb0, 0x51, 0x66, 0x98, 0x15,
			0x55, 0x55, 0x55, 0x08, 0xf1, 0xc6, 0x48, 0x40,
			0x00, 0x20, 0x10, 0x09),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf7, 0x0f),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_COMPRESSION_MODE, 0, 0x01),
	SM7325_PANEL_CMD(MIPI_DSI_PICTURE_PARAMETER_SET, 0,
			0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x09, 0x60,
			0x04, 0x38, 0x00, 0x28, 0x02, 0x1c, 0x02, 0x1c,
			0x02, 0x00, 0x02, 0x0e, 0x00, 0x20, 0x03, 0xdd,
			0x00, 0x07, 0x00, 0x0c, 0x02, 0x77, 0x02, 0x8b,
			0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00,
			0x06, 0x0b, 0x0b, 0x33, 0x0e, 0x1c, 0x2a, 0x38,
			0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7b,
			0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40,
			0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa, 0x19, 0xf8,
			0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xf6,
			0x2b, 0x34, 0x2b, 0x74, 0x3b, 0x74, 0x6b, 0xf4,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x00, 0x27, 0xf2),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf2, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf7, 0x0f),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x00, 0x2e, 0xf2),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf2, 0x55),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf7, 0x0f),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0xa5, 0xa5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf0, 0x5a, 0x5a),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb0, 0x00, 0x0a, 0xb5),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xb5, 0x00),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 0, 0xf7, 0x0f),
	SM7325_PANEL_CMD(MIPI_DSI_GENERIC_LONG_WRITE, 90, 0xf0, 0xa5, 0xa5),
};

static const struct sm7325_panel_desc amb667bv01_desc = {
	.boot_name = "A73_S6E3FC3_AMB667BV01",
	.mode = &amb667an01_mode,
	.on = SM7325_PANEL_SEQ(amb667bv01_on),
	.enable = SM7325_PANEL_SEQ(ams646yd01_enable),
	.off = SM7325_PANEL_SEQ(ams646yd01_off),
	.first_supply = "vci",
	.second_supply = "vddi",
	.max_brightness = 0x3ff,
	.slice_height = 40,
	.poweron_delay_us = 15000,
	.reset_assert_us = 10000,
	.reset_release_us = 15000,
	.hs_rate = 1125000000,
	.all_slices_per_packet = true,
};

static int sm7325_panel_send(struct sm7325_panel *ctx, const struct sm7325_panel_sequence *seq)
{
	struct mipi_dsi_msg msg = { .channel = ctx->dsi->channel };
	ssize_t ret;
	size_t i;

	if (seq->low_power)
		msg.flags = MIPI_DSI_MSG_USE_LPM;

	for (i = 0; i < seq->count; i++) {
		const struct sm7325_panel_cmd *cmd = &seq->commands[i];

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

static void sm7325_panel_power_off(struct sm7325_panel *ctx)
{
	ctx->powered = false;
	gpiod_set_value_cansleep(ctx->reset, 1);
	if (ctx->desc->poweroff_delay_us)
		fsleep(ctx->desc->poweroff_delay_us);
	regulator_disable(ctx->second_supply);
	regulator_disable(ctx->first_supply);
}

static int sm7325_panel_prepare(struct drm_panel *panel)
{
	struct sm7325_panel *ctx = container_of(panel, struct sm7325_panel, panel);
	int ret;

	mutex_lock(&ctx->lock);

	ret = regulator_enable(ctx->first_supply);
	if (ret)
		goto unlock;

	ret = regulator_enable(ctx->second_supply);
	if (ret) {
		regulator_disable(ctx->first_supply);
		goto unlock;
	}

	if (ctx->desc->poweron_delay_us)
		fsleep(ctx->desc->poweron_delay_us);

	if (ctx->desc->reset_assert_us) {
		ret = gpiod_set_value_cansleep(ctx->reset, 1);
		if (ret)
			goto power_off;
		fsleep(ctx->desc->reset_assert_us);
	}
	ret = gpiod_set_value_cansleep(ctx->reset, 0);
	if (ret)
		goto power_off;
	fsleep(ctx->desc->reset_release_us);

	ret = sm7325_panel_send(ctx, &ctx->desc->on);
	if (ret)
		goto power_off;

	ctx->powered = true;
	goto unlock;

power_off:
	sm7325_panel_power_off(ctx);
unlock:
	mutex_unlock(&ctx->lock);
	return ret;
}

static int sm7325_panel_enable_panel(struct drm_panel *panel)
{
	struct sm7325_panel *ctx = container_of(panel, struct sm7325_panel, panel);
	int ret;

	mutex_lock(&ctx->lock);
	ret = mipi_dsi_dcs_set_display_brightness_large(ctx->dsi,
				READ_ONCE(panel->backlight->props.brightness));
	if (!ret)
		ret = sm7325_panel_send(ctx, &ctx->desc->enable);
	mutex_unlock(&ctx->lock);

	return ret;
}

static int sm7325_panel_disable_panel(struct drm_panel *panel)
{
	struct sm7325_panel *ctx = container_of(panel, struct sm7325_panel, panel);
	int ret;

	mutex_lock(&ctx->lock);
	ret = sm7325_panel_send(ctx, &ctx->desc->off);
	mutex_unlock(&ctx->lock);

	return ret;
}

static int sm7325_panel_unprepare(struct drm_panel *panel)
{
	struct sm7325_panel *ctx = container_of(panel, struct sm7325_panel, panel);

	mutex_lock(&ctx->lock);
	sm7325_panel_power_off(ctx);
	mutex_unlock(&ctx->lock);

	return 0;
}

static int sm7325_panel_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	struct sm7325_panel *ctx = container_of(panel, struct sm7325_panel, panel);

	return drm_connector_helper_get_modes_fixed(connector, ctx->desc->mode);
}

static const struct drm_panel_funcs sm7325_panel_panel_funcs = {
	.prepare = sm7325_panel_prepare,
	.enable = sm7325_panel_enable_panel,
	.disable = sm7325_panel_disable_panel,
	.unprepare = sm7325_panel_unprepare,
	.get_modes = sm7325_panel_get_modes,
};

static int sm7325_panel_update_brightness(struct backlight_device *backlight)
{
	struct sm7325_panel *ctx = bl_get_data(backlight);
	int ret = 0;

	mutex_lock(&ctx->lock);
	if (ctx->powered)
		ret = mipi_dsi_dcs_set_display_brightness_large(ctx->dsi,
					backlight_get_brightness(backlight));
	mutex_unlock(&ctx->lock);

	return ret;
}

static const struct backlight_ops sm7325_panel_backlight_ops = {
	.update_status = sm7325_panel_update_brightness,
};

#define SM7325_PANEL(_panel, _desc) \
	(IS_ENABLED(CONFIG_PANEL_##_panel) ? &(_desc) : NULL)

static const struct sm7325_panel_desc *sm7325_panel_select(struct device *dev)
{
	static const struct sm7325_panel_desc * const a73_panels[] = {
		SM7325_PANEL(SW83109_BF067XMM_A73_FHD, bf067xmm_desc),
		SM7325_PANEL(SW83109_WM6676Z21_FHD, wm6676z21_desc),
		SM7325_PANEL(S6E3HAB_AMB667AN01_A73_FHD, amb667an01_a73_desc),
		SM7325_PANEL(A73_S6E3FC3_AMB667BV01_FHD, amb667bv01_desc),
	};
	static const struct sm7325_panel_desc * const m52_panels[] = {
		SM7325_PANEL(S6E3FC3_AMS646YD01_LO_FHD, ams646yd01_desc),
		SM7325_PANEL(SW83109_BF067XMM_FHD, bf067xmm_m52_desc),
		SM7325_PANEL(S6E3HAB_AMB667AN01_FHD, amb667an01_m52_desc),
		SM7325_PANEL(S6E3FA9_AMB667UM36_FHD, amb667um36_desc),
	};
	const struct sm7325_panel_desc *desc = of_device_get_match_data(dev);
	const struct sm7325_panel_desc * const *panels;
	unsigned int count;
	unsigned int i;

	if (!desc || !sm7325_boot_panel[0] || !strcmp(sm7325_boot_panel, desc->boot_name))
		return desc;

	if (of_machine_is_compatible("samsung,a73xq")) {
		panels = a73_panels;
		count = ARRAY_SIZE(a73_panels);
	} else if (of_machine_is_compatible("samsung,m52xq")) {
		panels = m52_panels;
		count = ARRAY_SIZE(m52_panels);
	} else {
		return NULL;
	}

	for (i = 0; i < count; i++)
		if (panels[i] && !strcmp(sm7325_boot_panel, panels[i]->boot_name))
			return panels[i];

	return NULL;
}

static int sm7325_panel_probe(struct mipi_dsi_device *dsi)
{
	struct backlight_properties props = { .type = BACKLIGHT_RAW };
	struct device *dev = &dsi->dev;
	const struct sm7325_panel_desc *desc = sm7325_panel_select(dev);
	struct sm7325_panel *ctx;
	int ret;

	if (!desc)
		return dev_err_probe(dev, -ENODEV, "no driver for the selected panel\n");

	ctx = devm_drm_panel_alloc(dev, struct sm7325_panel, panel,
				   &sm7325_panel_panel_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->dsi = dsi;
	ctx->desc = desc;
	ret = devm_mutex_init(dev, &ctx->lock);
	if (ret)
		return ret;

	ctx->first_supply = devm_regulator_get(dev, desc->first_supply);
	if (IS_ERR(ctx->first_supply))
		return dev_err_probe(dev, PTR_ERR(ctx->first_supply),
				     "failed to get %s\n", desc->first_supply);

	ctx->second_supply = devm_regulator_get(dev, desc->second_supply);
	if (IS_ERR(ctx->second_supply))
		return dev_err_probe(dev, PTR_ERR(ctx->second_supply),
				     "failed to get %s\n", desc->second_supply);

	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset), "failed to get reset GPIO\n");

	props.max_brightness = desc->max_brightness;
	props.brightness = desc->max_brightness;
	ctx->panel.backlight = devm_backlight_device_register(dev, dev_name(dev), dev, ctx,
							     &sm7325_panel_backlight_ops, &props);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "failed to register backlight\n");

	ctx->dsc = (struct drm_dsc_config) {
		.dsc_version_major = 1,
		.dsc_version_minor = 1,
		.slice_height = desc->slice_height,
		.slice_width = 540,
		.slice_count = 2,
		.bits_per_component = 8,
		.bits_per_pixel = 8 << 4,
		.block_pred_enable = true,
	};

	dsi->dsc = desc->slice_height ? &ctx->dsc : NULL;
	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = desc->all_slices_per_packet ? MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT : 0;
	dsi->hs_rate = desc->hs_rate;

	mipi_dsi_set_drvdata(dsi, ctx);
	ctx->panel.prepare_prev_first = true;
	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret) {
		drm_panel_remove(&ctx->panel);
		dsi->dsc = NULL;
		return dev_err_probe(dev, ret, "failed to attach panel\n");
	}

	return 0;
}

static void sm7325_panel_remove(struct mipi_dsi_device *dsi)
{
	struct sm7325_panel *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
	dsi->dsc = NULL;
}

static const struct of_device_id sm7325_panel_of_match[] = {
	{
		.compatible = "boe,bf067xmm-a73",
		.data = SM7325_PANEL(SW83109_BF067XMM_A73_FHD, bf067xmm_desc),
	},
	{
		.compatible = "boe,bf067xmm-m52",
		.data = SM7325_PANEL(SW83109_BF067XMM_FHD, bf067xmm_m52_desc),
	},
	{
		.compatible = "samsung,ams646yd01-lo",
		.data = SM7325_PANEL(S6E3FC3_AMS646YD01_LO_FHD, ams646yd01_desc),
	},
	{ }
};
MODULE_DEVICE_TABLE(of, sm7325_panel_of_match);

static struct mipi_dsi_driver sm7325_panel_driver = {
	.probe = sm7325_panel_probe,
	.remove = sm7325_panel_remove,
	.driver = {
		.name = "panel-samsung-sm7325",
		.of_match_table = sm7325_panel_of_match,
	},
};
module_mipi_dsi_driver(sm7325_panel_driver);

MODULE_DESCRIPTION("Samsung SM7325 AMOLED panel driver");
MODULE_LICENSE("GPL");
