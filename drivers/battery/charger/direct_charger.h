/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SAMSUNG_DIRECT_CHARGER_H
#define _SAMSUNG_DIRECT_CHARGER_H

#include <linux/i2c.h>
#include <linux/pm.h>
#include <linux/regmap.h>

struct samsung_dc_sample {
	int input_uv;
	int input_ua;
	int battery_uv;
	bool online;
	bool active;
	bool fault;
	bool voltage_loop;
};

struct samsung_dc_chip {
	const char *name;
	int min_uv;
	int max_uv;
	int input_min_ua;
	int topoff_ua;
	int preset_offset_uv;
	int ready_ms;
	int (*probe)(struct regmap *map);
	int (*prepare)(struct regmap *map, int voltage_uv, int current_ua);
	int (*set_enable)(struct regmap *map, bool enable);
	int (*sample)(struct regmap *map, struct samsung_dc_sample *sample);
	int (*kick)(struct regmap *map);
};

int samsung_dc_probe(struct i2c_client *client, const struct samsung_dc_chip *chip);
void samsung_dc_shutdown(struct i2c_client *client);
extern const struct dev_pm_ops samsung_dc_pm_ops;

#endif
