// SPDX-License-Identifier: GPL-2.0-only
/*
 * V4L2 subdevice driver for the Samsung S5K3L6 / S5K3L6XX 1/3" 13M CMOS image sensor.
 *
 * Copyright (C) 2020-2021 Purism SPC
 * Copyright (C) 2026 Santiago Villavicencio <villavicencioandrs@gmail.com>
 *
 * Based on S5K5BAF driver
 * Copyright (C) 2013, Samsung Electronics Co., Ltd.
 * Andrzej Hajda <a.hajda@samsung.com>
 *
 * Based on S5K6AA driver authored by Sylwester Nawrocki
 * Copyright (C) 2013, Samsung Electronics Co., Ltd.
 *
 * Register sequence and power-on reset pulse derived from Purism's GPL-2.0-only
 * s5k3l6xx driver (https://source.puri.sm/Librem5/linux, branch pureos/latest,
 * commit d5d5adb2fe5f), adapted for Linux v4l2-cci, TITAN_TOP runtime PM gating,
 * and 19.2 MHz / 24 MHz / 25 MHz MCLK inputs.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/units.h>

#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

#define S5K3L6XX_CHIP_ID			0x30c6
#define S5K3L6XX_REG_CHIP_ID			CCI_REG16(0x0000)
#define S5K3L6XX_REG_REVISION_NUMBER		CCI_REG8(0x0002)

#define S5K3L6XX_NATIVE_WIDTH			4208U
#define S5K3L6XX_NATIVE_HEIGHT			3120U
#define S5K3L6XX_DATA_LANES			4U

#define S5K3L6XX_MCLK_19P2MHZ			19200000UL
#define S5K3L6XX_MCLK_24MHZ			24000000UL
#define S5K3L6XX_MCLK_25MHZ			25000000UL

#define S5K3L6XX_LINK_FREQ_600MHZ		(600ULL * HZ_PER_MHZ)

#define S5K3L6XX_REG_CTRL_MODE			CCI_REG8(0x0100)
#define S5K3L6XX_MODE_STANDBY			0x00
#define S5K3L6XX_MODE_STREAMING			0x01

#define S5K3L6XX_REG_IMAGE_ORIENTATION		CCI_REG8(0x0101)
#define S5K3L6XX_HFLIP				BIT(0)
#define S5K3L6XX_VFLIP				BIT(1)

#define S5K3L6XX_REG_DATA_FORMAT		CCI_REG16(0x0112)
#define S5K3L6XX_DATA_FORMAT_RAW10		0x0a0a

#define S5K3L6XX_REG_LANE_MODE			CCI_REG8(0x0114)
#define S5K3L6XX_REG_EXTCLK_FREQ		CCI_REG16(0x0136)

#define S5K3L6XX_REG_EXPOSURE			CCI_REG16(0x0202)
#define S5K3L6XX_EXPOSURE_MIN			2
#define S5K3L6XX_EXPOSURE_STEP			1
#define S5K3L6XX_EXPOSURE_MARGIN		2
#define S5K3L6XX_EXPOSURE_DEFAULT		0x03de

#define S5K3L6XX_REG_ANALOG_GAIN		CCI_REG16(0x0204)
#define S5K3L6XX_ANALOG_GAIN_MIN		0x0020
#define S5K3L6XX_ANALOG_GAIN_MAX		0x0200
#define S5K3L6XX_ANALOG_GAIN_STEP		1
#define S5K3L6XX_ANALOG_GAIN_DEFAULT		0x0020

#define S5K3L6XX_REG_DIGITAL_GAIN		CCI_REG16(0x020e)
#define S5K3L6XX_DIGITAL_GAIN_MIN		0x0100
#define S5K3L6XX_DIGITAL_GAIN_MAX		0x0300
#define S5K3L6XX_DIGITAL_GAIN_STEP		1
#define S5K3L6XX_DIGITAL_GAIN_DEFAULT		0x0100

#define S5K3L6XX_REG_VT_PIX_CLK_DIV		CCI_REG16(0x0300)
#define S5K3L6XX_REG_PRE_PLL_CLK_DIV		CCI_REG16(0x0304)
#define S5K3L6XX_REG_PLL_MULTIPLIER		CCI_REG16(0x0306)
#define S5K3L6XX_REG_OP_PRE_PLL_CLK_DIV		CCI_REG16(0x030c)
#define S5K3L6XX_REG_OP_PLL_MULTIPLIER		CCI_REG16(0x030e)
#define S5K3L6XX_REG_OP_POST_SCALER		CCI_REG8(0x3c17)
#define S5K3L6XX_REG_PLL_PD			CCI_REG8(0x3c1e)

#define S5K3L6XX_REG_VTS			CCI_REG16(0x0340)
#define S5K3L6XX_VTS_MAX			0xffffU
#define S5K3L6XX_REG_HTS			CCI_REG16(0x0342)

#define S5K3L6XX_REG_TEST_PATTERN		CCI_REG16(0x0600)
#define S5K3L6XX_REG_REQUESTED_LINK_RATE	CCI_REG16(0x0820)

struct s5k3l6xx_pll_cfg {
	u32 mclk_hz;
	u32 pixel_rate;
	u16 extclk_reg;
	u16 pre_pll_clk_div;
	u16 pll_multiplier;
	u16 vt_pix_clk_div;
	u16 op_pre_pll_clk_div;
	u16 op_pll_multiplier;
	u8 op_post_scaler;
};

struct s5k3l6xx_reg_list {
	const struct cci_reg_sequence *regs;
	unsigned int num_regs;
};

struct s5k3l6xx_mode {
	u32 width;
	u32 height;
	u32 hts;
	u32 vts_min;
	u32 vts_def;
	struct v4l2_rect crop;
	struct s5k3l6xx_reg_list reg_list;
};

struct s5k3l6xx {
	struct device *dev;
	struct regmap *regmap;
	struct clk *mclk;
	struct gpio_desc *reset_gpio;
	struct regulator *regulators[3];

	const struct s5k3l6xx_pll_cfg *pll;
	const struct s5k3l6xx_mode *mode;

	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *hflip;
	struct v4l2_ctrl *vflip;
};

static inline struct s5k3l6xx *to_s5k3l6xx(struct v4l2_subdev *sd)
{
	return container_of(sd, struct s5k3l6xx, sd);
}

static const char * const s5k3l6xx_supply_names[] = {
	"vddio",
	"vdda",
	"vddd",
};

static const s64 s5k3l6xx_link_freq_menu[] = {
	S5K3L6XX_LINK_FREQ_600MHZ,
};

static const u32 s5k3l6xx_mbus_formats[] = {
	MEDIA_BUS_FMT_SGRBG10_1X10,
	MEDIA_BUS_FMT_SRGGB10_1X10,
	MEDIA_BUS_FMT_SBGGR10_1X10,
	MEDIA_BUS_FMT_SGBRG10_1X10,
};

static const struct s5k3l6xx_pll_cfg s5k3l6xx_pll_configs[] = {
	{
		/*
		 * 19.2 MHz MCLK -> VCO 480 MHz, vt_pix_clk = 320 MHz,
		 * MIPI link_freq = 19.2 / 4 * 125 = 600 MHz (1200 Mbps/lane).
		 */
		.mclk_hz = S5K3L6XX_MCLK_19P2MHZ,
		.pixel_rate = 320000000U,
		.extclk_reg = 0x1333,
		.pre_pll_clk_div = 4,
		.pll_multiplier = 100,
		.vt_pix_clk_div = 6,
		.op_pre_pll_clk_div = 4,
		.op_pll_multiplier = 125,
		.op_post_scaler = 0,
	},
	{
		/*
		 * 24.0 MHz MCLK -> VCO 480 MHz, vt_pix_clk = 320 MHz,
		 * MIPI link_freq = 24.0 / 4 * 100 = 600 MHz (1200 Mbps/lane).
		 */
		.mclk_hz = S5K3L6XX_MCLK_24MHZ,
		.pixel_rate = 320000000U,
		.extclk_reg = 0x1800,
		.pre_pll_clk_div = 4,
		.pll_multiplier = 80,
		.vt_pix_clk_div = 6,
		.op_pre_pll_clk_div = 4,
		.op_pll_multiplier = 100,
		.op_post_scaler = 0,
	},
	{
		/*
		 * 25.0 MHz MCLK -> VCO 500 MHz, vt_pix_clk = 333.33 MHz,
		 * MIPI link_freq = 25.0 / 4 * 96 = 600 MHz (1200 Mbps/lane).
		 */
		.mclk_hz = S5K3L6XX_MCLK_25MHZ,
		.pixel_rate = 333333333U,
		.extclk_reg = 0x1900,
		.pre_pll_clk_div = 4,
		.pll_multiplier = 80,
		.vt_pix_clk_div = 6,
		.op_pre_pll_clk_div = 4,
		.op_pll_multiplier = 96,
		.op_post_scaler = 0,
	},
};

static const struct cci_reg_sequence s5k3l6xx_common_regs[] = {
	{ CCI_REG16(0x3002), 0x0e00 },
	{ CCI_REG16(0x3006), 0x1000 },
	{ CCI_REG16(0x300a), 0x0c00 },
	{ CCI_REG16(0x3018), 0xc500 },
	{ CCI_REG16(0x3024), 0x0016 },
	{ CCI_REG16(0x306a), 0x2f4c },
	{ CCI_REG16(0x3070), 0x3d00 },
	{ CCI_REG16(0x3072), 0x0013 },
	{ CCI_REG16(0x3074), 0x0977 },
	{ CCI_REG16(0x3076), 0x9411 },
	{ CCI_REG16(0x307a), 0x0d20 },
	{ CCI_REG16(0x3084), 0x1314 },
	{ CCI_REG16(0x309c), 0x0640 },
	{ CCI_REG16(0x309e), 0x002d },
	{ CCI_REG16(0x3266), 0x0001 },
	{ CCI_REG16(0x3452), 0x0000 },
	{ CCI_REG16(0x345a), 0x0000 },
	{ CCI_REG16(0x345c), 0x0000 },
	{ CCI_REG16(0x345e), 0x0000 },
	{ CCI_REG16(0x3460), 0x0000 },
	{ CCI_REG16(0x38da), 0x000a },
	{ CCI_REG16(0x38dc), 0x000b },
	{ CCI_REG16(0x38d6), 0x000a },
	{ CCI_REG16(0x3932), 0x1000 },
	{ CCI_REG16(0x393e), 0x4000 },
	{ CCI_REG16(0x3c36), 0x2800 },
	{ CCI_REG16(0x3c38), 0x0028 },
	{ CCI_REG8(0x38a1),  0x7e },
	{ CCI_REG8(0x3403),  0x47 },
	{ S5K3L6XX_REG_DATA_FORMAT, S5K3L6XX_DATA_FORMAT_RAW10 },
	{ S5K3L6XX_REG_LANE_MODE, S5K3L6XX_DATA_LANES - 1 },
	{ S5K3L6XX_REG_REQUESTED_LINK_RATE, 1200 },
};

static const struct cci_reg_sequence mode_4208x3120_regs[] = {
	{ CCI_REG16(0x034c), 0x1070 },
	{ CCI_REG16(0x034e), 0x0c30 },
	{ CCI_REG16(0x0346), 0x0008 },
	{ CCI_REG16(0x034a), 0x0c37 },
	{ CCI_REG16(0x0344), 0x0008 },
	{ CCI_REG16(0x0348), 0x1077 },
	{ CCI_REG8(0x0900),  0x00 },
	{ CCI_REG8(0x0387),  0x01 },
	{ CCI_REG16(0x3090), 0x8800 },
	{ CCI_REG16(0x314a), 0x5f00 },
	{ CCI_REG16(0x32b2), 0x0000 },
	{ CCI_REG16(0x32b4), 0x0000 },
	{ CCI_REG16(0x32b6), 0x0000 },
	{ CCI_REG16(0x32b8), 0x0000 },
	{ CCI_REG16(0x3238), 0x000c },
	{ CCI_REG16(0x380c), 0x0090 },
};

static const struct cci_reg_sequence mode_2104x1560_regs[] = {
	{ CCI_REG16(0x034c), 0x0838 },
	{ CCI_REG16(0x034e), 0x0618 },
	{ CCI_REG16(0x0346), 0x0008 },
	{ CCI_REG16(0x034a), 0x0c37 },
	{ CCI_REG16(0x0344), 0x0008 },
	{ CCI_REG16(0x0348), 0x1077 },
	{ CCI_REG8(0x0900),  0x01 },
	{ CCI_REG8(0x0901),  0x22 },
	{ CCI_REG8(0x0387),  0x03 },
	{ CCI_REG16(0x3090), 0x8000 },
	{ CCI_REG16(0x314a), 0x5f02 },
	{ CCI_REG16(0x32b2), 0x0003 },
	{ CCI_REG16(0x32b4), 0x0003 },
	{ CCI_REG16(0x32b6), 0x0003 },
	{ CCI_REG16(0x32b8), 0x0003 },
	{ CCI_REG16(0x3238), 0x000b },
	{ CCI_REG16(0x380c), 0x0049 },
};

static const struct cci_reg_sequence mode_1052x780_regs[] = {
	{ CCI_REG16(0x034c), 0x041c },
	{ CCI_REG16(0x034e), 0x030c },
	{ CCI_REG16(0x0346), 0x0008 },
	{ CCI_REG16(0x034a), 0x0c37 },
	{ CCI_REG16(0x0344), 0x0008 },
	{ CCI_REG16(0x0348), 0x1077 },
	{ CCI_REG8(0x0900),  0x01 },
	{ CCI_REG8(0x0901),  0x44 },
	{ CCI_REG8(0x0387),  0x07 },
	{ CCI_REG16(0x3090), 0x8000 },
	{ CCI_REG16(0x314a), 0x5f02 },
	{ CCI_REG16(0x32b2), 0x0006 },
	{ CCI_REG16(0x32b4), 0x0006 },
	{ CCI_REG16(0x32b6), 0x0006 },
	{ CCI_REG16(0x32b8), 0x0006 },
	{ CCI_REG16(0x3238), 0x000a },
	{ CCI_REG16(0x380c), 0x003b },
};

static const struct s5k3l6xx_mode s5k3l6xx_supported_modes[] = {
	{
		.width = 4208,
		.height = 3120,
		.hts = 4896,
		.vts_min = 3260,
		.vts_def = 3260,
		.crop = {
			.left = 0,
			.top = 0,
			.width = 4208,
			.height = 3120,
		},
		.reg_list = {
			.regs = mode_4208x3120_regs,
			.num_regs = ARRAY_SIZE(mode_4208x3120_regs),
		},
	},
	{
		.width = 2104,
		.height = 1560,
		.hts = 5104,
		.vts_min = 1634,
		.vts_def = 2089,
		.crop = {
			.left = 0,
			.top = 0,
			.width = 4208,
			.height = 3120,
		},
		.reg_list = {
			.regs = mode_2104x1560_regs,
			.num_regs = ARRAY_SIZE(mode_2104x1560_regs),
		},
	},
	{
		.width = 1052,
		.height = 780,
		.hts = 4896,
		.vts_min = 817,
		.vts_def = 1090,
		.crop = {
			.left = 0,
			.top = 0,
			.width = 4208,
			.height = 3120,
		},
		.reg_list = {
			.regs = mode_1052x780_regs,
			.num_regs = ARRAY_SIZE(mode_1052x780_regs),
		},
	},
};

static const char * const s5k3l6xx_test_pattern_menu[] = {
	"Disabled",
	"Solid color",
	"Color bars",
	"Fade to grey color bars",
	"PN9",
};

static const struct s5k3l6xx_pll_cfg *s5k3l6xx_find_pll(u32 mclk_hz)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(s5k3l6xx_pll_configs); i++) {
		if (s5k3l6xx_pll_configs[i].mclk_hz == mclk_hz)
			return &s5k3l6xx_pll_configs[i];
	}

	return NULL;
}

static u32 s5k3l6xx_get_format_code(struct s5k3l6xx *s5k3l6xx)
{
	unsigned int idx;

	idx = (s5k3l6xx->vflip->val ? 2 : 0) | (s5k3l6xx->hflip->val ? 1 : 0);

	return s5k3l6xx_mbus_formats[idx];
}

static void s5k3l6xx_update_pad_format(struct s5k3l6xx *s5k3l6xx,
				       const struct s5k3l6xx_mode *mode,
				       struct v4l2_mbus_framefmt *fmt)
{
	fmt->code = s5k3l6xx_get_format_code(s5k3l6xx);
	fmt->width = mode->width;
	fmt->height = mode->height;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int s5k3l6xx_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct s5k3l6xx *s5k3l6xx =
		container_of(ctrl->handler, struct s5k3l6xx, ctrl_handler);
	const struct s5k3l6xx_mode *mode = s5k3l6xx->mode;
	s64 exposure_max;
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		exposure_max = mode->height + ctrl->val - S5K3L6XX_EXPOSURE_MARGIN;
		__v4l2_ctrl_modify_range(s5k3l6xx->exposure,
					 S5K3L6XX_EXPOSURE_MIN,
					 exposure_max,
					 S5K3L6XX_EXPOSURE_STEP,
					 min_t(s64, s5k3l6xx->exposure->val, exposure_max));
	}

	if (pm_runtime_get_if_in_use(s5k3l6xx->dev) == 0)
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_ANALOGUE_GAIN:
		ret = cci_write(s5k3l6xx->regmap, S5K3L6XX_REG_ANALOG_GAIN,
				ctrl->val, NULL);
		break;
	case V4L2_CID_DIGITAL_GAIN:
		ret = cci_write(s5k3l6xx->regmap, S5K3L6XX_REG_DIGITAL_GAIN,
				ctrl->val, NULL);
		break;
	case V4L2_CID_EXPOSURE:
		ret = cci_write(s5k3l6xx->regmap, S5K3L6XX_REG_EXPOSURE,
				ctrl->val, NULL);
		break;
	case V4L2_CID_HBLANK:
		ret = cci_write(s5k3l6xx->regmap, S5K3L6XX_REG_HTS,
				mode->width + ctrl->val, NULL);
		break;
	case V4L2_CID_VBLANK:
		ret = cci_write(s5k3l6xx->regmap, S5K3L6XX_REG_VTS,
				mode->height + ctrl->val, NULL);
		break;
	case V4L2_CID_HFLIP:
	case V4L2_CID_VFLIP:
		ret = cci_write(s5k3l6xx->regmap, S5K3L6XX_REG_IMAGE_ORIENTATION,
				(s5k3l6xx->vflip->val ? S5K3L6XX_VFLIP : 0) |
				(s5k3l6xx->hflip->val ? S5K3L6XX_HFLIP : 0),
				NULL);
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = cci_write(s5k3l6xx->regmap, S5K3L6XX_REG_TEST_PATTERN,
				ctrl->val, NULL);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	pm_runtime_put(s5k3l6xx->dev);

	return ret;
}

static const struct v4l2_ctrl_ops s5k3l6xx_ctrl_ops = {
	.s_ctrl = s5k3l6xx_set_ctrl,
};

static int s5k3l6xx_apply_pll(struct s5k3l6xx *s5k3l6xx)
{
	const struct s5k3l6xx_pll_cfg *pll = s5k3l6xx->pll;
	const struct cci_reg_sequence pll_regs[] = {
		{ S5K3L6XX_REG_EXTCLK_FREQ, pll->extclk_reg },
		{ S5K3L6XX_REG_VT_PIX_CLK_DIV, pll->vt_pix_clk_div },
		{ S5K3L6XX_REG_PRE_PLL_CLK_DIV, pll->pre_pll_clk_div },
		{ S5K3L6XX_REG_PLL_MULTIPLIER, pll->pll_multiplier },
		{ S5K3L6XX_REG_OP_PRE_PLL_CLK_DIV, pll->op_pre_pll_clk_div },
		{ S5K3L6XX_REG_OP_PLL_MULTIPLIER, pll->op_pll_multiplier },
		{ S5K3L6XX_REG_OP_POST_SCALER, pll->op_post_scaler },
	};

	return cci_multi_reg_write(s5k3l6xx->regmap, pll_regs,
				   ARRAY_SIZE(pll_regs), NULL);
}

static int s5k3l6xx_enable_streams(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *state,
				   u32 pad, u64 streams_mask)
{
	struct s5k3l6xx *s5k3l6xx = to_s5k3l6xx(sd);
	const struct s5k3l6xx_mode *mode = s5k3l6xx->mode;
	int ret;

	ret = pm_runtime_resume_and_get(s5k3l6xx->dev);
	if (ret < 0)
		return ret;

	ret = s5k3l6xx_apply_pll(s5k3l6xx);
	if (ret)
		goto err_pm_put;

	ret = cci_multi_reg_write(s5k3l6xx->regmap,
				  s5k3l6xx_common_regs,
				  ARRAY_SIZE(s5k3l6xx_common_regs), NULL);
	if (ret)
		goto err_pm_put;

	ret = cci_multi_reg_write(s5k3l6xx->regmap,
				  mode->reg_list.regs,
				  mode->reg_list.num_regs, NULL);
	if (ret)
		goto err_pm_put;

	ret = __v4l2_ctrl_handler_setup(&s5k3l6xx->ctrl_handler);
	if (ret)
		goto err_pm_put;

	ret = cci_write(s5k3l6xx->regmap, S5K3L6XX_REG_PLL_PD, 0x01, NULL);
	if (ret)
		goto err_pm_put;

	ret = cci_write(s5k3l6xx->regmap, S5K3L6XX_REG_CTRL_MODE,
			S5K3L6XX_MODE_STREAMING, NULL);
	if (ret)
		goto err_pm_put;

	ret = cci_write(s5k3l6xx->regmap, S5K3L6XX_REG_PLL_PD, 0x00, NULL);
	if (ret)
		goto err_pm_put;

	return 0;

err_pm_put:
	pm_runtime_put_autosuspend(s5k3l6xx->dev);
	return ret;
}

static int s5k3l6xx_disable_streams(struct v4l2_subdev *sd,
				    struct v4l2_subdev_state *state,
				    u32 pad, u64 streams_mask)
{
	struct s5k3l6xx *s5k3l6xx = to_s5k3l6xx(sd);
	int ret;

	ret = cci_write(s5k3l6xx->regmap, S5K3L6XX_REG_CTRL_MODE,
			S5K3L6XX_MODE_STANDBY, NULL);
	if (ret)
		dev_err(s5k3l6xx->dev, "failed to stop streaming: %d\n", ret);

	pm_runtime_put_autosuspend(s5k3l6xx->dev);

	return ret;
}

static int s5k3l6xx_set_pad_format(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *state,
				   struct v4l2_subdev_format *fmt)
{
	struct s5k3l6xx *s5k3l6xx = to_s5k3l6xx(sd);
	const struct s5k3l6xx_mode *mode;
	s64 hblank, vblank_min, vblank_def, exposure_max;

	mode = v4l2_find_nearest_size(s5k3l6xx_supported_modes,
				      ARRAY_SIZE(s5k3l6xx_supported_modes),
				      width, height,
				      fmt->format.width, fmt->format.height);

	s5k3l6xx_update_pad_format(s5k3l6xx, mode, &fmt->format);

	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE && s5k3l6xx->mode != mode) {
		s5k3l6xx->mode = mode;

		hblank = mode->hts - mode->width;
		__v4l2_ctrl_modify_range(s5k3l6xx->hblank, hblank, hblank, 1, hblank);
		__v4l2_ctrl_s_ctrl(s5k3l6xx->hblank, hblank);

		vblank_min = mode->vts_min - mode->height;
		vblank_def = mode->vts_def - mode->height;
		__v4l2_ctrl_modify_range(s5k3l6xx->vblank, vblank_min,
					 S5K3L6XX_VTS_MAX - mode->height,
					 1, vblank_def);
		__v4l2_ctrl_s_ctrl(s5k3l6xx->vblank, vblank_def);

		exposure_max = mode->vts_def - S5K3L6XX_EXPOSURE_MARGIN;
		__v4l2_ctrl_modify_range(s5k3l6xx->exposure,
					 S5K3L6XX_EXPOSURE_MIN,
					 exposure_max,
					 S5K3L6XX_EXPOSURE_STEP,
					 min_t(s64, S5K3L6XX_EXPOSURE_DEFAULT,
					       exposure_max));
		__v4l2_ctrl_s_ctrl(s5k3l6xx->exposure,
				   min_t(s64, S5K3L6XX_EXPOSURE_DEFAULT,
					 exposure_max));
	}

	*v4l2_subdev_state_get_format(state, 0) = fmt->format;

	return 0;
}

static int s5k3l6xx_enum_mbus_code(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *sd_state,
				   struct v4l2_subdev_mbus_code_enum *code)
{
	struct s5k3l6xx *s5k3l6xx = to_s5k3l6xx(sd);

	if (code->index > 0)
		return -EINVAL;

	code->code = s5k3l6xx_get_format_code(s5k3l6xx);

	return 0;
}

static int s5k3l6xx_enum_frame_size(struct v4l2_subdev *sd,
				    struct v4l2_subdev_state *sd_state,
				    struct v4l2_subdev_frame_size_enum *fse)
{
	struct s5k3l6xx *s5k3l6xx = to_s5k3l6xx(sd);

	if (fse->index >= ARRAY_SIZE(s5k3l6xx_supported_modes))
		return -EINVAL;

	if (fse->code != s5k3l6xx_get_format_code(s5k3l6xx))
		return -EINVAL;

	fse->min_width = s5k3l6xx_supported_modes[fse->index].width;
	fse->max_width = fse->min_width;
	fse->min_height = s5k3l6xx_supported_modes[fse->index].height;
	fse->max_height = fse->min_height;

	return 0;
}

static int s5k3l6xx_get_selection(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_selection *sel)
{
	struct s5k3l6xx *s5k3l6xx = to_s5k3l6xx(sd);

	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:
		sel->r = s5k3l6xx->mode->crop;
		return 0;
	case V4L2_SEL_TGT_NATIVE_SIZE:
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
		sel->r.left = 0;
		sel->r.top = 0;
		sel->r.width = S5K3L6XX_NATIVE_WIDTH;
		sel->r.height = S5K3L6XX_NATIVE_HEIGHT;
		return 0;
	default:
		return -EINVAL;
	}
}

static int s5k3l6xx_init_state(struct v4l2_subdev *sd,
			       struct v4l2_subdev_state *state)
{
	struct s5k3l6xx *s5k3l6xx = to_s5k3l6xx(sd);
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_TRY,
		.pad = 0,
		.format = {
			.width = s5k3l6xx_supported_modes[0].width,
			.height = s5k3l6xx_supported_modes[0].height,
		},
	};

	s5k3l6xx_update_pad_format(s5k3l6xx, &s5k3l6xx_supported_modes[0],
				   &fmt.format);
	*v4l2_subdev_state_get_format(state, 0) = fmt.format;

	return 0;
}

static const struct v4l2_subdev_video_ops s5k3l6xx_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_pad_ops s5k3l6xx_pad_ops = {
	.set_fmt = s5k3l6xx_set_pad_format,
	.get_fmt = v4l2_subdev_get_fmt,
	.get_selection = s5k3l6xx_get_selection,
	.enum_mbus_code = s5k3l6xx_enum_mbus_code,
	.enum_frame_size = s5k3l6xx_enum_frame_size,
	.enable_streams = s5k3l6xx_enable_streams,
	.disable_streams = s5k3l6xx_disable_streams,
};

static const struct v4l2_subdev_ops s5k3l6xx_subdev_ops = {
	.video = &s5k3l6xx_video_ops,
	.pad = &s5k3l6xx_pad_ops,
};

static const struct v4l2_subdev_internal_ops s5k3l6xx_internal_ops = {
	.init_state = s5k3l6xx_init_state,
};

static const struct media_entity_operations s5k3l6xx_subdev_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static int s5k3l6xx_identify_sensor(struct s5k3l6xx *s5k3l6xx)
{
	u64 chip_id, rev = 0;
	int ret;

	ret = cci_read(s5k3l6xx->regmap, S5K3L6XX_REG_CHIP_ID, &chip_id, NULL);
	if (ret)
		return dev_err_probe(s5k3l6xx->dev, ret,
				     "failed to read chip id\n");

	if (chip_id != S5K3L6XX_CHIP_ID)
		return dev_err_probe(s5k3l6xx->dev, -ENODEV,
				     "chip id mismatch: expected 0x%04x, got 0x%04llx\n",
				     S5K3L6XX_CHIP_ID, chip_id);

	cci_read(s5k3l6xx->regmap, S5K3L6XX_REG_REVISION_NUMBER, &rev, NULL);
	dev_info(s5k3l6xx->dev, "identified Samsung S5K3L6 (id 0x%04llx rev 0x%02llx)\n",
		 chip_id, rev);

	return 0;
}

static int s5k3l6xx_check_hwcfg(struct s5k3l6xx *s5k3l6xx)
{
	struct fwnode_handle *fwnode = dev_fwnode(s5k3l6xx->dev);
	struct fwnode_handle *ep;
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	unsigned long freq_bitmap;
	int ret;

	if (!fwnode)
		return -ENODEV;

	ep = fwnode_graph_get_next_endpoint(fwnode, NULL);
	if (!ep)
		return -EINVAL;

	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus_cfg);
	fwnode_handle_put(ep);
	if (ret)
		return ret;

	if (bus_cfg.bus.mipi_csi2.num_data_lanes != S5K3L6XX_DATA_LANES) {
		dev_err(s5k3l6xx->dev, "invalid number of data lanes: %u\n",
			bus_cfg.bus.mipi_csi2.num_data_lanes);
		ret = -EINVAL;
		goto out_free;
	}

	if (!bus_cfg.nr_of_link_frequencies) {
		dev_err(s5k3l6xx->dev, "no link-frequencies property specified\n");
		ret = -EINVAL;
		goto out_free;
	}

	ret = v4l2_link_freq_to_bitmap(s5k3l6xx->dev, bus_cfg.link_frequencies,
				       bus_cfg.nr_of_link_frequencies,
				       s5k3l6xx_link_freq_menu,
				       ARRAY_SIZE(s5k3l6xx_link_freq_menu),
				       &freq_bitmap);

out_free:
	v4l2_fwnode_endpoint_free(&bus_cfg);
	return ret;
}

static int s5k3l6xx_enable_supplies(struct s5k3l6xx *s5k3l6xx)
{
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(s5k3l6xx_supply_names); i++) {
		if (!s5k3l6xx->regulators[i])
			continue;
		ret = regulator_enable(s5k3l6xx->regulators[i]);
		if (ret) {
			while (i--) {
				if (s5k3l6xx->regulators[i])
					regulator_disable(s5k3l6xx->regulators[i]);
			}
			return ret;
		}
	}

	return 0;
}

static void s5k3l6xx_disable_supplies(struct s5k3l6xx *s5k3l6xx)
{
	unsigned int i = ARRAY_SIZE(s5k3l6xx_supply_names);

	while (i--) {
		if (s5k3l6xx->regulators[i])
			regulator_disable(s5k3l6xx->regulators[i]);
	}
}

static int s5k3l6xx_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k3l6xx *s5k3l6xx = to_s5k3l6xx(sd);
	int ret;

	ret = s5k3l6xx_enable_supplies(s5k3l6xx);
	if (ret) {
		dev_err(dev, "failed to enable supplies: %d\n", ret);
		return ret;
	}

	ret = clk_prepare_enable(s5k3l6xx->mclk);
	if (ret) {
		dev_err(dev, "failed to enable MCLK: %d\n", ret);
		goto err_supplies_off;
	}

	usleep_range(1000, 1500);
	gpiod_set_value_cansleep(s5k3l6xx->reset_gpio, 0);
	usleep_range(400, 800);
	gpiod_set_value_cansleep(s5k3l6xx->reset_gpio, 1);
	usleep_range(400, 800);
	gpiod_set_value_cansleep(s5k3l6xx->reset_gpio, 0);
	usleep_range(10000, 12000);

	return 0;

err_supplies_off:
	s5k3l6xx_disable_supplies(s5k3l6xx);
	return ret;
}

static int s5k3l6xx_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k3l6xx *s5k3l6xx = to_s5k3l6xx(sd);

	gpiod_set_value_cansleep(s5k3l6xx->reset_gpio, 1);
	usleep_range(100, 200);
	clk_disable_unprepare(s5k3l6xx->mclk);
	s5k3l6xx_disable_supplies(s5k3l6xx);

	return 0;
}

static int s5k3l6xx_init_controls(struct s5k3l6xx *s5k3l6xx)
{
	const struct s5k3l6xx_mode *mode = s5k3l6xx->mode;
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl_handler *hdl = &s5k3l6xx->ctrl_handler;
	s64 hblank, vblank_min, vblank_def, exposure_max;
	int ret;

	ret = v4l2_fwnode_device_parse(s5k3l6xx->dev, &props);
	if (ret)
		return ret;

	ret = v4l2_ctrl_handler_init(hdl, 12);
	if (ret)
		return ret;

	s5k3l6xx->link_freq = v4l2_ctrl_new_int_menu(hdl, &s5k3l6xx_ctrl_ops,
						     V4L2_CID_LINK_FREQ,
						     ARRAY_SIZE(s5k3l6xx_link_freq_menu) - 1,
						     0, s5k3l6xx_link_freq_menu);
	if (s5k3l6xx->link_freq)
		s5k3l6xx->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	s5k3l6xx->pixel_rate = v4l2_ctrl_new_std(hdl, &s5k3l6xx_ctrl_ops,
						 V4L2_CID_PIXEL_RATE,
						 s5k3l6xx->pll->pixel_rate,
						 s5k3l6xx->pll->pixel_rate,
						 1, s5k3l6xx->pll->pixel_rate);

	hblank = mode->hts - mode->width;
	s5k3l6xx->hblank = v4l2_ctrl_new_std(hdl, &s5k3l6xx_ctrl_ops,
					     V4L2_CID_HBLANK,
					     hblank, hblank, 1, hblank);
	if (s5k3l6xx->hblank)
		s5k3l6xx->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	vblank_min = mode->vts_min - mode->height;
	vblank_def = mode->vts_def - mode->height;
	s5k3l6xx->vblank = v4l2_ctrl_new_std(hdl, &s5k3l6xx_ctrl_ops,
					     V4L2_CID_VBLANK,
					     vblank_min,
					     S5K3L6XX_VTS_MAX - mode->height,
					     1, vblank_def);

	exposure_max = mode->vts_def - S5K3L6XX_EXPOSURE_MARGIN;
	s5k3l6xx->exposure = v4l2_ctrl_new_std(hdl, &s5k3l6xx_ctrl_ops,
					       V4L2_CID_EXPOSURE,
					       S5K3L6XX_EXPOSURE_MIN,
					       exposure_max,
					       S5K3L6XX_EXPOSURE_STEP,
					       min_t(s64, S5K3L6XX_EXPOSURE_DEFAULT,
						     exposure_max));

	v4l2_ctrl_new_std(hdl, &s5k3l6xx_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  S5K3L6XX_ANALOG_GAIN_MIN, S5K3L6XX_ANALOG_GAIN_MAX,
			  S5K3L6XX_ANALOG_GAIN_STEP, S5K3L6XX_ANALOG_GAIN_DEFAULT);

	v4l2_ctrl_new_std(hdl, &s5k3l6xx_ctrl_ops, V4L2_CID_DIGITAL_GAIN,
			  S5K3L6XX_DIGITAL_GAIN_MIN, S5K3L6XX_DIGITAL_GAIN_MAX,
			  S5K3L6XX_DIGITAL_GAIN_STEP, S5K3L6XX_DIGITAL_GAIN_DEFAULT);

	s5k3l6xx->hflip = v4l2_ctrl_new_std(hdl, &s5k3l6xx_ctrl_ops,
					    V4L2_CID_HFLIP, 0, 1, 1, 0);
	s5k3l6xx->vflip = v4l2_ctrl_new_std(hdl, &s5k3l6xx_ctrl_ops,
					    V4L2_CID_VFLIP, 0, 1, 1, 0);

	v4l2_ctrl_new_std_menu_items(hdl, &s5k3l6xx_ctrl_ops,
				     V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(s5k3l6xx_test_pattern_menu) - 1,
				     0, 0, s5k3l6xx_test_pattern_menu);

	ret = v4l2_ctrl_new_fwnode_properties(hdl, &s5k3l6xx_ctrl_ops, &props);
	if (ret || hdl->error) {
		ret = ret ? ret : hdl->error;
		v4l2_ctrl_handler_free(hdl);
		return ret;
	}

	s5k3l6xx->sd.ctrl_handler = hdl;

	return 0;
}

static int s5k3l6xx_probe(struct i2c_client *client)
{
	struct s5k3l6xx *s5k3l6xx;
	unsigned long mclk_freq;
	unsigned int i;
	int ret;

	s5k3l6xx = devm_kzalloc(&client->dev, sizeof(*s5k3l6xx), GFP_KERNEL);
	if (!s5k3l6xx)
		return -ENOMEM;

	s5k3l6xx->dev = &client->dev;
	v4l2_i2c_subdev_init(&s5k3l6xx->sd, client, &s5k3l6xx_subdev_ops);

	s5k3l6xx->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(s5k3l6xx->regmap))
		return dev_err_probe(s5k3l6xx->dev, PTR_ERR(s5k3l6xx->regmap),
				     "failed to init CCI regmap\n");

	s5k3l6xx->mclk = devm_v4l2_sensor_clk_get(s5k3l6xx->dev, NULL);
	if (IS_ERR(s5k3l6xx->mclk))
		return dev_err_probe(s5k3l6xx->dev, PTR_ERR(s5k3l6xx->mclk),
				     "failed to get MCLK clock\n");

	mclk_freq = clk_get_rate(s5k3l6xx->mclk);
	s5k3l6xx->pll = s5k3l6xx_find_pll(mclk_freq);
	if (!s5k3l6xx->pll)
		return dev_err_probe(s5k3l6xx->dev, -EINVAL,
				     "unsupported MCLK rate: %lu Hz\n",
				     mclk_freq);

	ret = s5k3l6xx_check_hwcfg(s5k3l6xx);
	if (ret)
		return dev_err_probe(s5k3l6xx->dev, ret,
				     "failed to validate DT endpoint\n");

	s5k3l6xx->reset_gpio = devm_gpiod_get_optional(s5k3l6xx->dev, "reset",
						       GPIOD_OUT_HIGH);
	if (IS_ERR(s5k3l6xx->reset_gpio))
		return dev_err_probe(s5k3l6xx->dev, PTR_ERR(s5k3l6xx->reset_gpio),
				     "failed to get reset GPIO\n");

	for (i = 0; i < ARRAY_SIZE(s5k3l6xx_supply_names); i++) {
		struct regulator *reg;

		reg = devm_regulator_get_optional(s5k3l6xx->dev,
						  s5k3l6xx_supply_names[i]);
		if (IS_ERR(reg)) {
			ret = PTR_ERR(reg);
			if (ret != -ENODEV)
				return dev_err_probe(s5k3l6xx->dev, ret,
						     "failed to get %s supply\n",
						     s5k3l6xx_supply_names[i]);
			reg = NULL;
		}
		s5k3l6xx->regulators[i] = reg;
	}

	/*
	 * Keep runtime PM enabled before the first power-on so power-domains
	 * (such as camcc TITAN_TOP_GDSC gating MCLK) are active when enabling MCLK.
	 */
	pm_runtime_enable(s5k3l6xx->dev);
	ret = pm_runtime_resume_and_get(s5k3l6xx->dev);
	if (ret) {
		dev_err_probe(s5k3l6xx->dev, ret, "failed to power on sensor\n");
		goto err_pm_disable;
	}

	ret = s5k3l6xx_identify_sensor(s5k3l6xx);
	if (ret)
		goto err_pm_put;

	s5k3l6xx->mode = &s5k3l6xx_supported_modes[0];
	ret = s5k3l6xx_init_controls(s5k3l6xx);
	if (ret) {
		dev_err_probe(s5k3l6xx->dev, ret, "failed to init controls\n");
		goto err_pm_put;
	}

	s5k3l6xx->sd.state_lock = s5k3l6xx->ctrl_handler.lock;
	s5k3l6xx->sd.internal_ops = &s5k3l6xx_internal_ops;
	s5k3l6xx->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	s5k3l6xx->sd.entity.ops = &s5k3l6xx_subdev_entity_ops;
	s5k3l6xx->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	s5k3l6xx->pad.flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&s5k3l6xx->sd.entity, 1, &s5k3l6xx->pad);
	if (ret) {
		dev_err_probe(s5k3l6xx->dev, ret, "failed to init media pads\n");
		goto err_ctrl_free;
	}

	ret = v4l2_subdev_init_finalize(&s5k3l6xx->sd);
	if (ret) {
		dev_err_probe(s5k3l6xx->dev, ret, "failed to finalize subdev\n");
		goto err_entity_cleanup;
	}

	ret = v4l2_async_register_subdev_sensor(&s5k3l6xx->sd);
	if (ret) {
		dev_err_probe(s5k3l6xx->dev, ret, "failed to register subdev\n");
		goto err_subdev_cleanup;
	}

	pm_runtime_set_autosuspend_delay(s5k3l6xx->dev, 1000);
	pm_runtime_use_autosuspend(s5k3l6xx->dev);
	pm_runtime_put_autosuspend(s5k3l6xx->dev);

	return 0;

err_subdev_cleanup:
	v4l2_subdev_cleanup(&s5k3l6xx->sd);
err_entity_cleanup:
	media_entity_cleanup(&s5k3l6xx->sd.entity);
err_ctrl_free:
	v4l2_ctrl_handler_free(&s5k3l6xx->ctrl_handler);
err_pm_put:
	pm_runtime_put_sync(s5k3l6xx->dev);
err_pm_disable:
	pm_runtime_disable(s5k3l6xx->dev);
	return ret;
}

static void s5k3l6xx_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct s5k3l6xx *s5k3l6xx = to_s5k3l6xx(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(sd->ctrl_handler);
	pm_runtime_disable(s5k3l6xx->dev);
	if (!pm_runtime_status_suspended(s5k3l6xx->dev)) {
		s5k3l6xx_power_off(s5k3l6xx->dev);
		pm_runtime_set_suspended(s5k3l6xx->dev);
	}
}

static const struct dev_pm_ops s5k3l6xx_pm_ops = {
	SET_RUNTIME_PM_OPS(s5k3l6xx_power_off, s5k3l6xx_power_on, NULL)
};

static const struct of_device_id s5k3l6xx_of_match[] = {
	{ .compatible = "samsung,s5k3l6" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, s5k3l6xx_of_match);

static struct i2c_driver s5k3l6xx_i2c_driver = {
	.driver = {
		.name = "s5k3l6xx",
		.pm = &s5k3l6xx_pm_ops,
		.of_match_table = s5k3l6xx_of_match,
	},
	.probe = s5k3l6xx_probe,
	.remove = s5k3l6xx_remove,
};

module_i2c_driver(s5k3l6xx_i2c_driver);

MODULE_DESCRIPTION("Samsung S5K3L6 / S5K3L6XX 13M image sensor driver");
MODULE_AUTHOR("Martin Kepplinger <martin.kepplinger@puri.sm>");
MODULE_AUTHOR("Dorota Czaplejewicz <dorota.czaplejewicz@puri.sm>");
MODULE_AUTHOR("Santiago Villavicencio <villavicencioandrs@gmail.com>");
MODULE_LICENSE("GPL");
