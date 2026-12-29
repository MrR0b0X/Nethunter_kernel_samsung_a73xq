// SPDX-License-Identifier: GPL-2.0-only

#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/usb/pd.h>
#include <linux/workqueue.h>

#include "direct_charger.h"

/* TCPM's power_supply ONLINE values for a fixed and a PPS contract. */
#define DC_TCPM_FIXED			1
#define DC_TCPM_PPS			2
#define DC_PPS_VOLT_STEP_UV		(RDO_PROG_VOLT_MV_STEP * 1000)
#define DC_PPS_CURRENT_STEP_UA		(RDO_PROG_CURR_MA_STEP * 1000)
#define DC_BATTERY_MIN_UV		3100000
#define DC_BATTERY_MAX_UV		4420000
#define DC_BATTERY_TEMP_MIN		100
#define DC_BATTERY_TEMP_MAX		390
#define DC_WORK_MS			2000
#define DC_CV_SAMPLES			3

struct samsung_dc {
	struct device *dev;
	struct regmap *map;
	const struct samsung_dc_chip *chip;
	struct power_supply *pps;
	struct power_supply *buck;
	struct power_supply *battery;
	struct power_supply *psy;
	struct mutex lock;
	struct delayed_work work;
	struct samsung_dc_sample last_sample;
	int battery_limit_uv;
	int input_limit_ua;
	int request_uv;
	int request_ua;
	int min_uv;
	int max_uv;
	unsigned int taper_count;
	bool prepared;
	bool isolated;
	bool pps_owned;
	bool running;
	bool fault;
	bool stopping;
};

static int dc_get(struct power_supply *psy, enum power_supply_property prop, int *result)
{
	union power_supply_propval value;
	int ret;

	ret = power_supply_get_property(psy, prop, &value);
	if (!ret)
		*result = value.intval;
	return ret;
}

static int dc_set(struct power_supply *psy, enum power_supply_property prop, int intval)
{
	union power_supply_propval value = { .intval = intval };

	return power_supply_set_property(psy, prop, &value);
}

static int dc_check_battery(struct samsung_dc *dc, int *battery_uv)
{
	int temp, health, ret;

	ret = dc_get(dc->buck, POWER_SUPPLY_PROP_HEALTH, &health);
	if (ret)
		return ret;
	if (health != POWER_SUPPLY_HEALTH_GOOD)
		return -EAGAIN;

	ret = dc_get(dc->battery, POWER_SUPPLY_PROP_TEMP, &temp);
	if (ret)
		return ret;
	if (temp < DC_BATTERY_TEMP_MIN || temp > DC_BATTERY_TEMP_MAX)
		return -ERANGE;

	ret = dc_get(dc->battery, POWER_SUPPLY_PROP_VOLTAGE_NOW, battery_uv);
	if (ret)
		return ret;
	if (*battery_uv < DC_BATTERY_MIN_UV || *battery_uv > dc->battery_limit_uv + 20000)
		return -ERANGE;

	return 0;
}

static bool dc_restore_pending(struct samsung_dc *dc)
{
	return dc->prepared || dc->pps_owned || dc->isolated;
}

/* Return to the fixed contract before restoring the switching charger. */
static int dc_stop(struct samsung_dc *dc)
{
	int online, ret = 0, err;

	dc->running = false;
	if (dc->prepared) {
		ret = dc->chip->set_enable(dc->map, false);
		if (!ret)
			dc->prepared = false;
	}

	if (dc->pps_owned) {
		err = dc_get(dc->pps, POWER_SUPPLY_PROP_ONLINE, &online);
		if (!err && online > DC_TCPM_FIXED)
			err = dc_set(dc->pps, POWER_SUPPLY_PROP_ONLINE, DC_TCPM_FIXED);
		if (!err)
			dc->pps_owned = false;
		if (!ret)
			ret = err;
	}

	if (dc->isolated && !dc->prepared && !dc->pps_owned) {
		err = dc_set(dc->buck, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
			     POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO);
		if (!err)
			dc->isolated = false;
		if (!ret)
			ret = err;
	}

	return ret;
}

static int dc_request_voltage(struct samsung_dc *dc, int target_uv)
{
	int ret, voltage_uv;

	ret = dc_set(dc->pps, POWER_SUPPLY_PROP_VOLTAGE_NOW, target_uv);
	if (ret)
		return ret;
	ret = dc_get(dc->pps, POWER_SUPPLY_PROP_VOLTAGE_NOW, &voltage_uv);
	if (ret)
		return ret;
	if (voltage_uv != target_uv)
		return -ERANGE;

	dc->request_uv = voltage_uv;
	return 0;
}

static int dc_start(struct samsung_dc *dc)
{
	struct samsung_dc_sample sample;
	int battery_uv, min_uv, max_uv, max_ua, current_ua, online, behaviour, target_uv;
	int ret;

	if (dc->running)
		return 0;
	if (dc_restore_pending(dc))
		return -EBUSY;

	ret = dc_check_battery(dc, &battery_uv);
	if (ret)
		return ret;
	if (battery_uv >= dc->battery_limit_uv - 50000)
		return -ERANGE;

	ret = dc_get(dc->pps, POWER_SUPPLY_PROP_ONLINE, &online);
	if (ret)
		return ret;
	if (online != DC_TCPM_FIXED)
		return -ENOLINK;

	ret = dc_get(dc->buck, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR, &behaviour);
	if (ret)
		return ret;
	if (behaviour != POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO)
		return -EBUSY;

	dc->prepared = true;
	ret = dc->chip->prepare(dc->map, dc->battery_limit_uv, dc->input_limit_ua);
	if (ret)
		return ret;

	dc->isolated = true;
	ret = dc_set(dc->buck, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
		     POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE);
	if (ret)
		return ret;

	dc->pps_owned = true;
	ret = dc_set(dc->pps, POWER_SUPPLY_PROP_ONLINE, DC_TCPM_PPS);
	if (ret)
		return ret;
	ret = dc_get(dc->pps, POWER_SUPPLY_PROP_VOLTAGE_MIN, &min_uv);
	if (ret)
		return ret;
	ret = dc_get(dc->pps, POWER_SUPPLY_PROP_VOLTAGE_MAX, &max_uv);
	if (ret)
		return ret;
	ret = dc_get(dc->pps, POWER_SUPPLY_PROP_CURRENT_MAX, &max_ua);
	if (ret)
		return ret;

	dc->min_uv = roundup(max(min_uv, dc->chip->min_uv), DC_PPS_VOLT_STEP_UV);
	dc->max_uv = rounddown(min(max_uv, dc->chip->max_uv), DC_PPS_VOLT_STEP_UV);
	dc->request_ua = rounddown(min(max_ua, dc->input_limit_ua), DC_PPS_CURRENT_STEP_UA);
	target_uv = roundup(max(dc->min_uv, 2 * battery_uv + dc->chip->preset_offset_uv),
			    DC_PPS_VOLT_STEP_UV);
	if (target_uv > dc->max_uv || dc->request_ua < dc->chip->input_min_ua)
		return -ERANGE;

	ret = dc_request_voltage(dc, target_uv);
	if (ret)
		return ret;
	ret = dc_set(dc->pps, POWER_SUPPLY_PROP_CURRENT_NOW, dc->request_ua);
	if (ret)
		return ret;
	ret = dc_get(dc->pps, POWER_SUPPLY_PROP_CURRENT_NOW, &current_ua);
	if (ret)
		return ret;
	if (current_ua != dc->request_ua)
		return -ERANGE;

	msleep(dc->chip->ready_ms);
	ret = dc_check_battery(dc, &battery_uv);
	if (ret)
		return ret;
	ret = dc->chip->sample(dc->map, &sample);
	if (ret)
		return ret;
	if (!sample.online || sample.input_uv < target_uv - 400000 ||
	    sample.input_uv > target_uv + 400000)
		return -EIO;
	ret = dc->chip->set_enable(dc->map, true);
	if (ret)
		return ret;
	msleep(dc->chip->ready_ms);
	ret = dc->chip->sample(dc->map, &sample);
	if (ret)
		return ret;
	if (!sample.active || sample.fault)
		return -EIO;

	dc->last_sample = sample;
	dc->taper_count = 0;
	dc->fault = false;
	dc->running = true;
	return 0;
}

static int dc_poll(struct samsung_dc *dc)
{
	struct samsung_dc_sample sample;
	int battery_uv, online, behaviour, target_uv, ret;

	ret = dc_get(dc->pps, POWER_SUPPLY_PROP_ONLINE, &online);
	if (ret)
		return ret;
	if (online != DC_TCPM_PPS)
		return -ENOLINK;
	ret = dc_get(dc->buck, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR, &behaviour);
	if (ret)
		return ret;
	if (behaviour != POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE)
		return -EBUSY;

	ret = dc_check_battery(dc, &battery_uv);
	if (ret)
		return ret;
	ret = dc->chip->sample(dc->map, &sample);
	if (ret)
		return ret;
	if (!sample.active || !sample.online || sample.fault ||
	    sample.battery_uv < DC_BATTERY_MIN_UV ||
	    sample.battery_uv > dc->battery_limit_uv + 50000 ||
	    sample.input_uv > dc->max_uv + 400000 || sample.input_ua > dc->input_limit_ua + 150000)
		return -EIO;
	dc->last_sample = sample;

	if (sample.voltage_loop && sample.input_ua <= dc->chip->topoff_ua) {
		if (++dc->taper_count >= DC_CV_SAMPLES)
			return dc_stop(dc);
	} else {
		dc->taper_count = 0;
	}

	target_uv = dc->request_uv;
	if (sample.voltage_loop || sample.input_ua > dc->request_ua + 50000)
		target_uv = max(dc->min_uv, target_uv - DC_PPS_VOLT_STEP_UV);
	else if (sample.input_ua < dc->request_ua - 100000)
		target_uv = min(dc->max_uv, target_uv + DC_PPS_VOLT_STEP_UV);

	/* Send a fresh Request even when the setpoint is unchanged. */
	ret = dc_request_voltage(dc, target_uv);
	if (!ret && dc->chip->kick)
		ret = dc->chip->kick(dc->map);
	return ret;
}

static void dc_work(struct work_struct *work)
{
	struct samsung_dc *dc = container_of(to_delayed_work(work), struct samsung_dc, work);
	int ret;

	{
		guard(mutex)(&dc->lock);

		if (dc->stopping)
			return;
		ret = dc->running ? dc_poll(dc) : dc_stop(dc);
		if (ret) {
			dc->fault = true;
			if (dc->running)
				dc_stop(dc);
			dev_warn_ratelimited(dc->dev, "direct charging stopped: %d\n", ret);
		}
		if (dc_restore_pending(dc))
			queue_delayed_work(system_freezable_wq, &dc->work, msecs_to_jiffies(DC_WORK_MS));
	}
	power_supply_changed(dc->psy);
}

static int dc_get_property(struct power_supply *psy, enum power_supply_property property,
			   union power_supply_propval *val)
{
	struct samsung_dc *dc = power_supply_get_drvdata(psy);

	guard(mutex)(&dc->lock);

	switch (property) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = dc->running;
		return 0;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = dc->fault ? POWER_SUPPLY_HEALTH_UNSPEC_FAILURE : POWER_SUPPLY_HEALTH_GOOD;
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = dc->running ? POWER_SUPPLY_STATUS_CHARGING :
					   POWER_SUPPLY_STATUS_NOT_CHARGING;
		return 0;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = dc->input_limit_ua;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		if (!dc->running)
			return -ENODATA;
		val->intval = property == POWER_SUPPLY_PROP_VOLTAGE_NOW ?
			      dc->last_sample.input_uv : dc->last_sample.input_ua;
		return 0;
	default:
		return -EINVAL;
	}
}

static int dc_set_property(struct power_supply *psy, enum power_supply_property property,
			   const union power_supply_propval *val)
{
	struct samsung_dc *dc = power_supply_get_drvdata(psy);
	int ret;

	if (property != POWER_SUPPLY_PROP_ONLINE || val->intval < 0 || val->intval > 1)
		return -EINVAL;

	{
		guard(mutex)(&dc->lock);

		if (dc->stopping)
			return -ESHUTDOWN;

		if (val->intval) {
			ret = dc_start(dc);
			if (ret) {
				dc->fault = true;
				if (!dc->running)
					dc_stop(dc);
			}
		} else {
			ret = dc_stop(dc);
		}
		if (dc_restore_pending(dc))
			queue_delayed_work(system_freezable_wq, &dc->work, msecs_to_jiffies(DC_WORK_MS));
	}
	power_supply_changed(dc->psy);
	return ret;
}

static enum power_supply_property dc_properties[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
};

static int dc_property_is_writeable(struct power_supply *psy, enum power_supply_property property)
{
	return property == POWER_SUPPLY_PROP_ONLINE;
}

static void dc_remove_action(void *data)
{
	struct samsung_dc *dc = data;

	mutex_lock(&dc->lock);
	dc->stopping = true;
	if (dc_stop(dc))
		dev_err(dc->dev, "unable to restore switching charge\n");
	mutex_unlock(&dc->lock);
	cancel_delayed_work_sync(&dc->work);
}

void samsung_dc_shutdown(struct i2c_client *client)
{
	dc_remove_action(i2c_get_clientdata(client));
}

static int samsung_dc_suspend(struct device *dev)
{
	struct samsung_dc *dc = dev_get_drvdata(dev);

	guard(mutex)(&dc->lock);
	return dc_stop(dc);
}

DEFINE_SIMPLE_DEV_PM_OPS(samsung_dc_pm_ops, samsung_dc_suspend, NULL);

static struct power_supply *dc_get_supply(struct device *dev, const char *property)
{
	struct power_supply *psy = devm_power_supply_get_by_reference(dev, property);

	return psy ?: ERR_PTR(-EPROBE_DEFER);
}

int samsung_dc_probe(struct i2c_client *client, const struct samsung_dc_chip *chip)
{
	static const struct regmap_config regmap_config = {
		.reg_bits = 8,
		.val_bits = 8,
		.max_register = 0xff,
	};
	struct device *dev = &client->dev;
	struct power_supply_config config = {};
	struct power_supply_desc *desc;
	struct samsung_dc *dc;
	u32 voltage, current_limit;
	int ret;

	dc = devm_kzalloc(dev, sizeof(*dc), GFP_KERNEL);
	if (!dc)
		return -ENOMEM;
	dc->dev = dev;
	dc->chip = chip;

	ret = device_property_read_u32(dev, "samsung,battery-voltage-limit-microvolt", &voltage);
	if (ret)
		return dev_err_probe(dev, ret, "missing direct charge voltage limit\n");
	ret = device_property_read_u32(dev, "samsung,input-current-limit-microamp", &current_limit);
	if (ret)
		return dev_err_probe(dev, ret, "missing direct charge input current limit\n");
	if (voltage < 4000000 || voltage > DC_BATTERY_MAX_UV ||
	    current_limit < chip->input_min_ua || current_limit > 2550000)
		return -EINVAL;

	dc->battery_limit_uv = voltage;
	dc->input_limit_ua = current_limit;
	dc->pps = dc_get_supply(dev, "samsung,pps-port");
	if (IS_ERR(dc->pps))
		return dev_err_probe(dev, PTR_ERR(dc->pps), "PPS port unavailable\n");
	dc->buck = dc_get_supply(dev, "samsung,switching-charger");
	if (IS_ERR(dc->buck))
		return dev_err_probe(dev, PTR_ERR(dc->buck), "switching charger unavailable\n");
	dc->battery = dc_get_supply(dev, "samsung,fuel-gauge");
	if (IS_ERR(dc->battery))
		return dev_err_probe(dev, PTR_ERR(dc->battery), "fuel gauge unavailable\n");

	dc->map = devm_regmap_init_i2c(client, &regmap_config);
	if (IS_ERR(dc->map))
		return PTR_ERR(dc->map);
	ret = chip->probe(dc->map);
	if (ret)
		return dev_err_probe(dev, ret, "direct charger unavailable\n");
	ret = chip->set_enable(dc->map, false);
	if (ret)
		return dev_err_probe(dev, ret, "cannot put direct charger in standby\n");

	ret = devm_mutex_init(dev, &dc->lock);
	if (ret)
		return ret;
	INIT_DELAYED_WORK(&dc->work, dc_work);

	desc = devm_kzalloc(dev, sizeof(*desc), GFP_KERNEL);
	if (!desc)
		return -ENOMEM;
	desc->name = chip->name;
	desc->type = POWER_SUPPLY_TYPE_MAINS;
	desc->properties = dc_properties;
	desc->num_properties = ARRAY_SIZE(dc_properties);
	desc->get_property = dc_get_property;
	desc->set_property = dc_set_property;
	desc->property_is_writeable = dc_property_is_writeable;
	config.drv_data = dc;
	config.fwnode = dev_fwnode(dev);
	dc->psy = devm_power_supply_register(dev, desc, &config);
	if (IS_ERR(dc->psy))
		return PTR_ERR(dc->psy);

	i2c_set_clientdata(client, dc);
	return devm_add_action_or_reset(dev, dc_remove_action, dc);
}
