// SPDX-License-Identifier: GPL-2.0-only
/*
 * Silicon Mitus SM5714 fuel gauge driver
 *
 * The SM5714 is an interface PMIC (switching charger, fuel gauge, MUIC,
 * flash LED driver). The fuel gauge answers on its own I2C address and is
 * powered from the battery, so it keeps its state (battery model tables,
 * calibration and learnt capacity) across reboots. This driver only reads
 * it: the battery model is programmed by the Samsung bootloader/Android
 * kernel and is left untouched here.
 *
 * Register layout and conversion formulas come from the Samsung
 * downstream driver (drivers/battery/fuelgauge/sm5714_fuelgauge).
 */

#include <linux/bits.h>
#include <linux/devm-helpers.h>
#include <linux/i2c.h>
#include <linux/math64.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

/* Registers (16 bit, little endian) */
#define SM5714_FG_REG_DEVICE_ID		0x00
#define SM5714_FG_REG_STATUS		0x03
#define SM5714_FG_STATUS_LOW_VOLTAGE	BIT(0)
#define SM5714_FG_REG_SYSTEM_STATUS	0x10
#define SM5714_FG_SYSTEM_STATUS_JIG	BIT(15)	/* nENQ4 high (JIG) */
#define SM5714_FG_SYSTEM_STATUS_INIT	BIT(12)	/* battery model loaded */
#define SM5714_FG_REG_AUX_STAT		0x22
#define SM5714_FG_AUX_STAT_I_RANGE	BIT(10)	/* current reads x2.5 */
#define SM5714_FG_REG_SRAM_RADDR	0x8c
#define SM5714_FG_REG_SRAM_RDATA	0x8d

/* SRAM addresses, read through SRAM_RADDR/SRAM_RDATA */
#define SM5714_FG_SRAM_SOC		0x00
#define SM5714_FG_SRAM_OCV		0x01
#define SM5714_FG_SRAM_VBAT		0x03
#define SM5714_FG_SRAM_CURRENT		0x05
#define SM5714_FG_SRAM_TEMPERATURE	0x07
#define SM5714_FG_SRAM_VBAT_AVG		0x08
#define SM5714_FG_SRAM_CURRENT_AVG	0x09
#define SM5714_FG_SRAM_Q_MAX		0x79
#define SM5714_FG_SRAM_USER_RESERV_1	0x8a
#define SM5714_FG_RESERV_I2C_ERROR	BIT(2)	/* model write not verified */

#define SM5714_FG_SIGN			BIT(15)
#define SM5714_FG_MAGNITUDE		GENMASK(14, 0)
#define SM5714_FG_ALERT_INTERVAL		(10 * HZ)

struct sm5714_fg {
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	struct delayed_work alert_work;
	int last_capacity_level;
	/* SRAM reads are an address write followed by a data read */
	struct mutex sram_lock;
};

static const struct regmap_config sm5714_fg_regmap_config = {
	.reg_bits = 8,
	.val_bits = 16,
	.val_format_endian = REGMAP_ENDIAN_LITTLE,
	.max_register = 0xff,
};

static int sm5714_fg_read_sram(struct sm5714_fg *fg, unsigned int addr,
			       unsigned int *val)
{
	int ret;

	mutex_lock(&fg->sram_lock);
	/* Selects the SRAM word to read; this does not modify fuel gauge state */
	ret = regmap_write(fg->regmap, SM5714_FG_REG_SRAM_RADDR, addr);
	if (!ret)
		ret = regmap_read(fg->regmap, SM5714_FG_REG_SRAM_RDATA, val);
	mutex_unlock(&fg->sram_lock);

	return ret;
}

/* VBAT: 2.7 V offset, 1/109 * 10 mV per LSB, bit 15 is the sign */
static int sm5714_fg_get_voltage(struct sm5714_fg *fg, unsigned int addr,
				 int *uv)
{
	unsigned int val;
	int mag, ret;

	ret = sm5714_fg_read_sram(fg, addr, &val);
	if (ret)
		return ret;

	mag = (val & SM5714_FG_MAGNITUDE) * 10000 / 109;
	*uv = 2700000 + ((val & SM5714_FG_SIGN) ? -mag : mag);

	return 0;
}

/* OCV: 1/2048 V per LSB */
static int sm5714_fg_get_ocv(struct sm5714_fg *fg, int *uv)
{
	unsigned int val;
	int ret;

	ret = sm5714_fg_read_sram(fg, SM5714_FG_SRAM_OCV, &val);
	if (ret)
		return ret;

	*uv = ((u64)val * 1000000) >> 11;

	return 0;
}

/*
 * Current: 1/2044 A per LSB (x2.5 in the high range), bit 15 set means
 * discharging. Positive values are charging, as the ABI expects.
 */
static int sm5714_fg_get_current(struct sm5714_fg *fg, unsigned int addr,
				 int *ua)
{
	unsigned int val, sys, aux;
	int cur, ret;

	ret = sm5714_fg_read_sram(fg, addr, &val);
	if (ret)
		return ret;

	ret = regmap_read(fg->regmap, SM5714_FG_REG_SYSTEM_STATUS, &sys);
	if (ret)
		return ret;

	ret = regmap_read(fg->regmap, SM5714_FG_REG_AUX_STAT, &aux);
	if (ret)
		return ret;

	cur = div_u64((u64)(val & SM5714_FG_MAGNITUDE) * 1000000, 2044);
	if (aux & SM5714_FG_AUX_STAT_I_RANGE)
		cur = cur * 5 / 2;
	if (val & SM5714_FG_SIGN)
		cur = -cur;

	/* With a JIG (nENQ4 high) the battery is bypassed */
	if (sys & SM5714_FG_SYSTEM_STATUS_JIG)
		cur = 0;

	*ua = cur;

	return 0;
}

/* SOC: 1/256 % per LSB */
static int sm5714_fg_get_capacity(struct sm5714_fg *fg, int *percent)
{
	unsigned int val;
	int ret;

	ret = sm5714_fg_read_sram(fg, SM5714_FG_SRAM_SOC, &val);
	if (ret)
		return ret;

	*percent = clamp(DIV_ROUND_CLOSEST(val, 256), 0, 100);

	return 0;
}

/* Fuel gauge die temperature: 2989/2^19 decidegree per LSB, bit 15 sign */
static int sm5714_fg_get_temp(struct sm5714_fg *fg, int *decicelsius)
{
	unsigned int val;
	int temp, ret;

	ret = sm5714_fg_read_sram(fg, SM5714_FG_SRAM_TEMPERATURE, &val);
	if (ret)
		return ret;

	temp = ((val & SM5714_FG_MAGNITUDE) * 10 * 2989) >> 19;
	*decicelsius = (val & SM5714_FG_SIGN) ? -temp : temp;

	return 0;
}

static int sm5714_fg_get_status(struct sm5714_fg *fg, int *status)
{
	union power_supply_propval val;
	int cur, ret;

	/* The charger knows best (charging, topped off, input present) */
	ret = power_supply_get_property_from_supplier(fg->psy,
						      POWER_SUPPLY_PROP_STATUS,
						      &val);
	if (!ret) {
		*status = val.intval;
		return 0;
	}

	ret = sm5714_fg_get_current(fg, SM5714_FG_SRAM_CURRENT_AVG, &cur);
	if (ret)
		return ret;

	if (cur > 0)
		*status = POWER_SUPPLY_STATUS_CHARGING;
	else if (cur < 0)
		*status = POWER_SUPPLY_STATUS_DISCHARGING;
	else
		*status = POWER_SUPPLY_STATUS_NOT_CHARGING;

	return 0;
}

static const enum power_supply_property sm5714_fg_properties[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_AVG,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_AVG,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CAPACITY_LEVEL,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_SCOPE,
};

static int sm5714_fg_get_capacity_level(struct sm5714_fg *fg, int *level)
{
	unsigned int status;
	int ret;

	ret = regmap_read(fg->regmap, SM5714_FG_REG_STATUS, &status);
	if (ret)
		return ret;

	*level = status & SM5714_FG_STATUS_LOW_VOLTAGE ?
		 POWER_SUPPLY_CAPACITY_LEVEL_CRITICAL :
		 POWER_SUPPLY_CAPACITY_LEVEL_NORMAL;
	return 0;
}

static int sm5714_fg_get_property(struct power_supply *psy,
				  enum power_supply_property psp,
				  union power_supply_propval *val)
{
	struct sm5714_fg *fg = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		return sm5714_fg_get_status(fg, &val->intval);
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		return 0;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		/* battery,technology = <2> in the stock DT */
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		return sm5714_fg_get_voltage(fg, SM5714_FG_SRAM_VBAT,
					     &val->intval);
	case POWER_SUPPLY_PROP_VOLTAGE_AVG:
		return sm5714_fg_get_voltage(fg, SM5714_FG_SRAM_VBAT_AVG,
					     &val->intval);
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		return sm5714_fg_get_ocv(fg, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		return sm5714_fg_get_current(fg, SM5714_FG_SRAM_CURRENT,
					     &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_AVG:
		return sm5714_fg_get_current(fg, SM5714_FG_SRAM_CURRENT_AVG,
					     &val->intval);
	case POWER_SUPPLY_PROP_CAPACITY:
		return sm5714_fg_get_capacity(fg, &val->intval);
	case POWER_SUPPLY_PROP_CAPACITY_LEVEL:
		return sm5714_fg_get_capacity_level(fg, &val->intval);
	case POWER_SUPPLY_PROP_TEMP:
		return sm5714_fg_get_temp(fg, &val->intval);
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_SYSTEM;
		return 0;
	default:
		return -EINVAL;
	}
}

static void sm5714_fg_external_power_changed(struct power_supply *psy)
{
	power_supply_changed(psy);
}

static void sm5714_fg_alert_poll(struct work_struct *work)
{
	struct sm5714_fg *fg = container_of(to_delayed_work(work), struct sm5714_fg,
					   alert_work);
	int level;

	if (!sm5714_fg_get_capacity_level(fg, &level) &&
	    level != fg->last_capacity_level) {
		fg->last_capacity_level = level;
		power_supply_changed(fg->psy);
	}

	queue_delayed_work(system_freezable_wq, &fg->alert_work, SM5714_FG_ALERT_INTERVAL);
}

static const struct power_supply_desc sm5714_fg_desc = {
	.name = "sm5714-fuel-gauge",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = sm5714_fg_properties,
	.num_properties = ARRAY_SIZE(sm5714_fg_properties),
	.get_property = sm5714_fg_get_property,
	.external_power_changed = sm5714_fg_external_power_changed,
};

static int sm5714_fg_check_init(struct sm5714_fg *fg)
{
	unsigned int id, sys, reserv, qmax;
	int ret;

	ret = regmap_read(fg->regmap, SM5714_FG_REG_DEVICE_ID, &id);
	if (ret)
		return dev_err_probe(fg->dev, ret, "failed to read device id\n");

	/* Same sanity check as the downstream mfd core */
	if (id > 0xff)
		return dev_err_probe(fg->dev, -ENODEV,
				     "unexpected device id 0x%04x\n", id);

	ret = regmap_read(fg->regmap, SM5714_FG_REG_SYSTEM_STATUS, &sys);
	if (ret)
		return ret;

	ret = sm5714_fg_read_sram(fg, SM5714_FG_SRAM_USER_RESERV_1, &reserv);
	if (ret)
		return ret;

	ret = sm5714_fg_read_sram(fg, SM5714_FG_SRAM_Q_MAX, &qmax);
	if (ret)
		return ret;

	dev_info(fg->dev, "id 0x%02x, status 0x%04x, reserved 0x%04x, qmax 0x%04x\n",
		 id, sys, reserv, qmax);

	/*
	 * The downstream driver loads the battery model only when this bit is
	 * clear (the gauge lost power or was reset). It is not reloaded here:
	 * readings stay valid, but SOC uses the chip's default model until
	 * the stock kernel has run once and reloaded it.
	 */
	if (!(sys & SM5714_FG_SYSTEM_STATUS_INIT))
		dev_warn(fg->dev, "battery model not loaded, capacity is inaccurate\n");
	else if (reserv & SM5714_FG_RESERV_I2C_ERROR)
		dev_warn(fg->dev, "battery model load was not verified, capacity may be inaccurate\n");

	if (sys & SM5714_FG_SYSTEM_STATUS_JIG)
		dev_warn(fg->dev, "JIG mode: voltage is VSYS, current is not measured\n");

	return 0;
}

static int sm5714_fg_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config psy_cfg = {};
	struct sm5714_fg *fg;
	int ret;

	fg = devm_kzalloc(dev, sizeof(*fg), GFP_KERNEL);
	if (!fg)
		return -ENOMEM;

	fg->dev = dev;

	ret = devm_mutex_init(dev, &fg->sram_lock);
	if (ret)
		return ret;

	fg->regmap = devm_regmap_init_i2c(client, &sm5714_fg_regmap_config);
	if (IS_ERR(fg->regmap))
		return dev_err_probe(dev, PTR_ERR(fg->regmap),
				     "failed to init regmap\n");

	ret = sm5714_fg_check_init(fg);
	if (ret)
		return ret;

	psy_cfg.drv_data = fg;
	psy_cfg.fwnode = dev_fwnode(dev);

	fg->psy = devm_power_supply_register(dev, &sm5714_fg_desc, &psy_cfg);
	if (IS_ERR(fg->psy))
		return dev_err_probe(dev, PTR_ERR(fg->psy),
				     "failed to register power supply\n");

	ret = devm_delayed_work_autocancel(dev, &fg->alert_work, sm5714_fg_alert_poll);
	if (ret)
		return ret;
	queue_delayed_work(system_freezable_wq, &fg->alert_work, 0);

	return 0;
}

static const struct of_device_id sm5714_fg_of_match[] = {
	{ .compatible = "siliconmitus,sm5714-fuel-gauge" },
	{ }
};
MODULE_DEVICE_TABLE(of, sm5714_fg_of_match);

static const struct i2c_device_id sm5714_fg_id[] = {
	{ "sm5714-fuel-gauge" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sm5714_fg_id);

static struct i2c_driver sm5714_fg_driver = {
	.driver = {
		.name = "sm5714-fuel-gauge",
		.of_match_table = sm5714_fg_of_match,
	},
	.probe = sm5714_fg_probe,
	.id_table = sm5714_fg_id,
};
module_i2c_driver(sm5714_fg_driver);

MODULE_AUTHOR("Phapoom Saksri <hello@mindhas403.dev>");
MODULE_DESCRIPTION("Silicon Mitus SM5714 fuel gauge driver");
MODULE_LICENSE("GPL");
