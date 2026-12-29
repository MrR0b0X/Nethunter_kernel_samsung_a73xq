// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2018 NXP Semiconductor. */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/module.h>

#include "../direct_charger.h"

#define PCA9468_ID		0x00
#define PCA9468_DEVICE_ID	0x18
#define PCA9468_INT_STATUS	0x03
#define PCA9468_V_OK		BIT(7)
#define PCA9468_NTC_FAULT	BIT(6)
#define PCA9468_STATUS_A	0x04
#define PCA9468_VFLOAT_LOOP	BIT(5)
#define PCA9468_FAULT_A		GENMASK(4, 0)
#define PCA9468_STATUS_B	0x05
#define PCA9468_ACTIVE		BIT(4)
#define PCA9468_FAULT_B		(GENMASK(7, 5) | GENMASK(1, 0))
#define PCA9468_ADC_IIN		0x08
#define PCA9468_ICHG		0x20
#define PCA9468_ICHG_LIMIT	GENMASK(6, 0)
#define PCA9468_IIN		0x21
#define PCA9468_LIMIT_INCREMENT	BIT(7)
#define PCA9468_IIN_LIMIT	GENMASK(5, 0)
#define PCA9468_START		0x22
#define PCA9468_SENSE_RESISTOR	BIT(7)
#define PCA9468_ENABLE_LOW	BIT(6)
#define PCA9468_STANDBY		BIT(5)
#define PCA9468_REVERSE_DETECT	BIT(4)
#define PCA9468_FREQUENCY	GENMASK(3, 0)
#define PCA9468_ADC_CONFIG	0x24
#define PCA9468_ADC_CHANNELS	(BIT(7) | BIT(6) | BIT(5) | BIT(3) | BIT(2) | BIT(1))
#define PCA9468_TEMPERATURE	0x25
#define PCA9468_TEMP_LIMIT	GENMASK(7, 6)
#define PCA9468_TEMP_LIMIT_EN	BIT(3)
#define PCA9468_NTC_EN		BIT(2)
#define PCA9468_V_FLOAT		0x27
#define PCA9468_SAFETY		0x28
#define PCA9468_WDT_ENABLE	BIT(7)
#define PCA9468_WDT_TIMEOUT	GENMASK(6, 5)
#define PCA9468_WDT_8S		3
#define PCA9468_OV_DELTA		GENMASK(1, 0)
#define PCA9468_OV_DELTA_30P	1
#define PCA9468_ADC_ACCESS	0x30
#define PCA9468_ADC_ADJUST	0x31
#define PCA9468_ADC_GAIN	GENMASK(7, 4)
#define PCA9468_ADC_IMPROVE	0x3d
#define PCA9468_ADC_IIN_IMPROVE	BIT(3)
#define PCA9468_ADC_MODE	0x3f
#define PCA9468_OCP_AVG		0x41
#define PCA9468_OCP_AVG_DISABLE	BIT(3)

static int pca9468_identify(struct regmap *map)
{
	unsigned int id;
	int ret;

	ret = regmap_read(map, PCA9468_ID, &id);
	if (ret || id != PCA9468_DEVICE_ID)
		ret = regmap_read(map, PCA9468_ID, &id);
	if (ret)
		return ret;
	if (id != PCA9468_DEVICE_ID)
		return -ENODEV;

	return 0;
}

static int pca9468_prepare(struct regmap *map, int voltage_uv, int current_ua)
{
	int ret, lock_ret;

	if (voltage_uv < 3725000 || voltage_uv > 4420000 || current_ua < 1000000 ||
	    current_ua > 2550000)
		return -EINVAL;

	/* Active-low enable, 5 milliohm shunt and frequency code 3 in stock DT. */
	ret = regmap_update_bits(map, PCA9468_START,
				  PCA9468_SENSE_RESISTOR | PCA9468_ENABLE_LOW | PCA9468_STANDBY |
				  PCA9468_REVERSE_DETECT | PCA9468_FREQUENCY,
				  PCA9468_ENABLE_LOW | PCA9468_STANDBY | PCA9468_REVERSE_DETECT |
				  FIELD_PREP(PCA9468_FREQUENCY, 3));
	if (ret)
		return ret;
	ret = regmap_update_bits(map, PCA9468_SAFETY, PCA9468_OV_DELTA | PCA9468_WDT_TIMEOUT,
				  PCA9468_OV_DELTA_30P |
				  FIELD_PREP(PCA9468_WDT_TIMEOUT, PCA9468_WDT_8S));
	if (ret)
		return ret;
	ret = regmap_update_bits(map, PCA9468_TEMPERATURE, PCA9468_TEMP_LIMIT,
				  FIELD_PREP(PCA9468_TEMP_LIMIT, 3));
	if (ret)
		return ret;

	ret = regmap_update_bits(map, PCA9468_IIN, PCA9468_LIMIT_INCREMENT | PCA9468_IIN_LIMIT,
				  DIV_ROUND_UP(current_ua + 50000, 100000));
	if (ret)
		return ret;
	ret = regmap_update_bits(map, PCA9468_ICHG, PCA9468_ICHG_LIMIT, current_ua / 50000);
	if (ret)
		return ret;
	ret = regmap_write(map, PCA9468_V_FLOAT, (voltage_uv - 3725000) / 5000);
	if (ret)
		return ret;
	ret = regmap_write(map, PCA9468_ADC_CONFIG, PCA9468_ADC_CHANNELS);
	if (ret)
		return ret;

	ret = regmap_write(map, PCA9468_ADC_ACCESS, 0x5b);
	if (ret)
		return ret;
	ret = regmap_write(map, PCA9468_ADC_MODE, 0x10);
	lock_ret = regmap_write(map, PCA9468_ADC_ACCESS, 0);
	return ret ?: lock_ret;
}

static int pca9468_enable(struct regmap *map)
{
	int ret, restore_ret;

	ret = regmap_write(map, PCA9468_ADC_ACCESS, 0x5b);
	if (ret)
		return ret;

	/* NXP's input-current measurement workaround during startup. */
	ret = regmap_clear_bits(map, PCA9468_ADC_IMPROVE, PCA9468_ADC_IIN_IMPROVE);
	if (!ret)
		ret = regmap_write(map, PCA9468_OCP_AVG, PCA9468_OCP_AVG_DISABLE);
	if (!ret)
		ret = regmap_write(map, 0x43, 1);
	if (!ret)
		ret = regmap_write(map, 0x4b, 0);
	if (!ret)
		ret = regmap_set_bits(map, PCA9468_SAFETY, PCA9468_WDT_ENABLE);
	if (!ret)
		ret = regmap_clear_bits(map, PCA9468_START, PCA9468_STANDBY);
	if (!ret)
		msleep(150);

	restore_ret = regmap_set_bits(map, PCA9468_ADC_IMPROVE, PCA9468_ADC_IIN_IMPROVE);
	ret = ret ?: restore_ret;
	restore_ret = regmap_clear_bits(map, PCA9468_OCP_AVG, PCA9468_OCP_AVG_DISABLE);
	ret = ret ?: restore_ret;
	restore_ret = regmap_write(map, PCA9468_ADC_ACCESS, 0);
	ret = ret ?: restore_ret;
	if (ret)
		return ret;

	return regmap_set_bits(map, PCA9468_TEMPERATURE, PCA9468_TEMP_LIMIT_EN | PCA9468_NTC_EN);
}

static int pca9468_set_enable(struct regmap *map, bool enable)
{
	int ret;

	if (enable)
		return pca9468_enable(map);

	ret = regmap_set_bits(map, PCA9468_START, PCA9468_STANDBY);
	if (ret)
		return ret;

	usleep_range(5000, 6000);
	return regmap_clear_bits(map, PCA9468_SAFETY, PCA9468_WDT_ENABLE);
}

static int pca9468_sample(struct regmap *map, struct samsung_dc_sample *sample)
{
	unsigned int adjust, start;
	u8 status[3], adc[7];
	int ret, input_ua, gain;

	ret = regmap_bulk_read(map, PCA9468_INT_STATUS, status, sizeof(status));
	if (ret)
		return ret;
	ret = regmap_read(map, PCA9468_START, &start);
	if (ret)
		return ret;
	ret = regmap_bulk_read(map, PCA9468_ADC_IIN, adc, sizeof(adc));
	if (ret)
		return ret;
	ret = regmap_read(map, PCA9468_ADC_ADJUST, &adjust);
	if (ret)
		return ret;

	input_ua = ((adc[1] & GENMASK(1, 0)) << 8 | adc[0]) * 4890;
	gain = sign_extend32(FIELD_GET(PCA9468_ADC_GAIN, adjust), 3);
	sample->input_ua = max(0, input_ua + (input_ua - 900000) * gain / 100);
	sample->input_uv = ((adc[3] & GENMASK(5, 0)) << 4 | adc[2] >> 4) * 16000;
	sample->battery_uv = ((adc[6] & GENMASK(1, 0)) << 8 | adc[5]) * 5000;
	sample->online = status[0] & PCA9468_V_OK;
	sample->active = !(start & PCA9468_STANDBY) && (status[2] & PCA9468_ACTIVE);
	sample->voltage_loop = status[1] & PCA9468_VFLOAT_LOOP;
	sample->fault = (status[0] & PCA9468_NTC_FAULT) || (status[1] & PCA9468_FAULT_A) ||
			(status[2] & PCA9468_FAULT_B);
	return 0;
}

static const struct samsung_dc_chip pca9468_chip = {
	.name = "pca9468-direct-charger",
	.min_uv = 8000000,
	.max_uv = 10500000,
	.input_min_ua = 1000000,
	.topoff_ua = 500000,
	.preset_offset_uv = 300000,
	.ready_ms = 250,
	.probe = pca9468_identify,
	.prepare = pca9468_prepare,
	.set_enable = pca9468_set_enable,
	.sample = pca9468_sample,
};

static int pca9468_probe(struct i2c_client *client)
{
	return samsung_dc_probe(client, &pca9468_chip);
}

static const struct of_device_id pca9468_of_match[] = {
	{ .compatible = "nxp,pca9468" },
	{}
};
MODULE_DEVICE_TABLE(of, pca9468_of_match);

static struct i2c_driver pca9468_driver = {
	.driver = {
		.name = "pca9468-direct-charger",
		.of_match_table = pca9468_of_match,
		.pm = pm_sleep_ptr(&samsung_dc_pm_ops),
	},
	.probe = pca9468_probe,
	.shutdown = samsung_dc_shutdown,
};
module_i2c_driver(pca9468_driver);

MODULE_DESCRIPTION("NXP PCA9468 direct charger");
MODULE_AUTHOR("Clark Kim <clark.kim@nxp.com>");
MODULE_LICENSE("GPL");
