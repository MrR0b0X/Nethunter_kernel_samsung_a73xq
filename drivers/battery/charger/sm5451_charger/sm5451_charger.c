// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2020 SiliconMitus Co.Ltd */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/module.h>

#include "../direct_charger.h"

#define SM5451_CNTL1		0x00
#define SM5451_RESET		BIT(7)
#define SM5451_MODE		GENMASK(6, 4)
#define SM5451_MODE_INIT	0
#define SM5451_MODE_FORWARD	2
#define SM5451_WATCHDOG		GENMASK(2, 0)
#define SM5451_WDT_40S		6
#define SM5451_CNTL2		0x01
#define SM5451_FREQ		GENMASK(7, 5)
#define SM5451_WDT_KICK		BIT(0)
#define SM5451_CNTL3		0x02
#define SM5451_DEVICE_ID	0x03
#define SM5451_ID		GENMASK(3, 0)
#define SM5451_CNTL4		0x05
#define SM5451_VBUS_OVP		0x06
#define SM5451_IBUS_PROT	0x07
#define SM5451_IBUS_UCP_EN	BIT(7)
#define SM5451_IBUS_LIMIT	GENMASK(5, 0)
#define SM5451_VBAT_OVP		0x08
#define SM5451_VBAT_LIMIT	GENMASK(6, 0)
#define SM5451_IBAT_OCP		0x09
#define SM5451_REG1		0x0a
#define SM5451_FLAG1		0x0b
#define SM5451_FLAG1_FAULTS	(BIT(4) | BIT(3) | BIT(2) | BIT(0))
#define SM5451_FLAG2		0x0d
#define SM5451_FLAG2_VBATREG	BIT(5)
#define SM5451_FLAG2_FAULTS	(GENMASK(7, 6) | GENMASK(3, 0))
#define SM5451_FLAG3		0x0f
#define SM5451_VBUS_OK		BIT(7)
#define SM5451_FLAG3_FAULTS	(BIT(5) | BIT(3) | BIT(2) | BIT(0))
#define SM5451_ADC_CNTL		0x11
#define SM5451_ADC_ENABLE	BIT(7)
#define SM5451_ADC_ONESHOT	BIT(6)
#define SM5451_VBUS_ADC		0x12
#define SM5451_ADC_HIGH		GENMASK(3, 0)
#define SM5451_CNTL5		0x61
#define SM5451_FLAG4		0x63
#define SM5451_FLAG4_THEMP	BIT(3)
#define SM5451_IBATOCP_DG	0x92
#define SM5451_VDSQRB_DG	0x95
#define SM5451_PRECHARGE	0xa0
#define SM5451_PRECHARGE_DONE	0xba

static int sm5451_identify(struct regmap *map)
{
	unsigned int id;
	int ret;

	ret = regmap_read(map, SM5451_DEVICE_ID, &id);
	if (ret)
		return ret;
	if (FIELD_GET(SM5451_ID, id) != 1)
		return -ENODEV;

	return 0;
}

static int sm5451_set_enable(struct regmap *map, bool enable)
{
	int ret, mode_ret;

	ret = regmap_write(map, SM5451_PRECHARGE, 0);
	if (ret && enable)
		return ret;

	mode_ret = regmap_update_bits(map, SM5451_CNTL1, SM5451_MODE,
				       FIELD_PREP(SM5451_MODE, enable ? SM5451_MODE_FORWARD :
						  SM5451_MODE_INIT));
	return ret ?: mode_ret;
}

static int sm5451_prepare(struct regmap *map, int voltage_uv, int current_ua)
{
	static const struct reg_sequence precharge[] = {
		{ SM5451_PRECHARGE, 0xea },
		{ SM5451_PRECHARGE, 0xae },
		{ SM5451_PRECHARGE_DONE, 0xb0 },
		{ 0xbd, 0x80 },
		{ 0xbf, 0x08 },
		{ 0xbc, 0x08 },
	};
	static const struct reg_sequence stock_protection[] = {
		{ SM5451_VBUS_OVP, 0xc6 },
		{ SM5451_IBAT_OCP, 0x7c },
		{ SM5451_CNTL3, 0xa3 },
		{ SM5451_CNTL4, 0x00 },
		{ SM5451_IBATOCP_DG, 0x88 },
		{ SM5451_VDSQRB_DG, 0x05 },
		{ SM5451_CNTL5, 0x3f },
		{ SM5451_REG1, 0x07 },
	};
	int voltage_mv = voltage_uv / 1000;
	int current_ma = current_ua / 1000;
	int limit_ma, ret;
	unsigned int freq, value;

	if (voltage_mv < 3800 || voltage_mv > 4420 || current_ma < 1000 ||
	    current_ma > 2550)
		return -EINVAL;

	ret = regmap_write_bits(map, SM5451_CNTL1, SM5451_RESET, SM5451_RESET);
	if (ret)
		return ret;
	ret = regmap_read_poll_timeout(map, SM5451_CNTL1, value, !(value & SM5451_RESET),
				      1500, 380000);
	if (ret)
		return ret;
	ret = regmap_multi_reg_write(map, stock_protection, ARRAY_SIZE(stock_protection));
	if (ret)
		return ret;

	ret = regmap_multi_reg_write(map, precharge, ARRAY_SIZE(precharge));
	if (ret)
		return ret;
	ret = regmap_read(map, SM5451_PRECHARGE_DONE, &value);
	if (ret)
		return ret;
	if (value != 0xb0)
		return -EIO;
	usleep_range(10000, 11000);

	/* Same frequency and input protection offsets as the stock 2:1 mode. */
	freq = current_ma <= 1100 ? 0 : current_ma <= 1700 ? 1 : 3;
	ret = regmap_update_bits(map, SM5451_CNTL2, SM5451_FREQ, FIELD_PREP(SM5451_FREQ, freq));
	if (ret)
		return ret;
	ret = regmap_update_bits(map, SM5451_CNTL1, SM5451_WATCHDOG,
				  FIELD_PREP(SM5451_WATCHDOG, SM5451_WDT_40S));
	if (ret)
		return ret;

	limit_ma = roundup(current_ma + (current_ma <= 1000 ? 600 : 300), 100) + 400;
	ret = regmap_update_bits(map, SM5451_IBUS_PROT, SM5451_IBUS_UCP_EN | SM5451_IBUS_LIMIT,
				  SM5451_IBUS_UCP_EN |
				  FIELD_PREP(SM5451_IBUS_LIMIT, (limit_ma - 500) / 100));
	if (ret)
		return ret;
	ret = regmap_update_bits(map, SM5451_VBAT_OVP, SM5451_VBAT_LIMIT,
				  FIELD_PREP(SM5451_VBAT_LIMIT, (voltage_mv + 200 - 4000) / 10));
	if (ret)
		return ret;

	return regmap_update_bits(map, SM5451_ADC_CNTL, SM5451_ADC_ENABLE | SM5451_ADC_ONESHOT,
				   SM5451_ADC_ENABLE);
}

static int sm5451_sample(struct regmap *map, struct samsung_dc_sample *sample)
{
	unsigned int control, flag1, flag2, flag3, flag4;
	u8 adc[6];
	int ret;

	ret = regmap_read(map, SM5451_CNTL1, &control);
	if (ret)
		return ret;
	ret = regmap_read(map, SM5451_FLAG1, &flag1);
	if (ret)
		return ret;
	ret = regmap_read(map, SM5451_FLAG2, &flag2);
	if (ret)
		return ret;
	ret = regmap_read(map, SM5451_FLAG3, &flag3);
	if (ret)
		return ret;
	ret = regmap_read(map, SM5451_FLAG4, &flag4);
	if (ret)
		return ret;
	ret = regmap_bulk_read(map, SM5451_VBUS_ADC, adc, sizeof(adc));
	if (ret)
		return ret;

	sample->input_uv = ((FIELD_GET(SM5451_ADC_HIGH, adc[0]) << 8) | adc[1]) * 4000;
	sample->input_ua = ((FIELD_GET(SM5451_ADC_HIGH, adc[2]) << 8) | adc[3]) * 2000;
	sample->battery_uv = ((FIELD_GET(SM5451_ADC_HIGH, adc[4]) << 8) | adc[5]) * 2000;
	sample->online = flag3 & SM5451_VBUS_OK;
	sample->active = FIELD_GET(SM5451_MODE, control) == SM5451_MODE_FORWARD;
	sample->voltage_loop = flag2 & SM5451_FLAG2_VBATREG;
	sample->fault = (flag1 & SM5451_FLAG1_FAULTS) || (flag2 & SM5451_FLAG2_FAULTS) ||
			(flag3 & SM5451_FLAG3_FAULTS) || (flag4 & SM5451_FLAG4_THEMP);
	return 0;
}

static int sm5451_kick(struct regmap *map)
{
	return regmap_write_bits(map, SM5451_CNTL2, SM5451_WDT_KICK, SM5451_WDT_KICK);
}

static const struct samsung_dc_chip sm5451_chip = {
	.name = "sm5451-direct-charger",
	.min_uv = 8200000,
	.max_uv = 11000000,
	.input_min_ua = 1000000,
	.topoff_ua = 900000,
	.preset_offset_uv = 200000,
	.ready_ms = 250,
	.probe = sm5451_identify,
	.prepare = sm5451_prepare,
	.set_enable = sm5451_set_enable,
	.sample = sm5451_sample,
	.kick = sm5451_kick,
};

static int sm5451_probe(struct i2c_client *client)
{
	return samsung_dc_probe(client, &sm5451_chip);
}

static const struct of_device_id sm5451_of_match[] = {
	{ .compatible = "siliconmitus,sm5451" },
	{}
};
MODULE_DEVICE_TABLE(of, sm5451_of_match);

static struct i2c_driver sm5451_driver = {
	.driver = {
		.name = "sm5451-direct-charger",
		.of_match_table = sm5451_of_match,
		.pm = pm_sleep_ptr(&samsung_dc_pm_ops),
	},
	.probe = sm5451_probe,
	.shutdown = samsung_dc_shutdown,
};
module_i2c_driver(sm5451_driver);

MODULE_DESCRIPTION("Silicon Mitus SM5451 direct charger");
MODULE_LICENSE("GPL");
