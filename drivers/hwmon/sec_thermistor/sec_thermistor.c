// SPDX-License-Identifier: GPL-2.0-only
/*
 * sec_thermistor.c - SEC Thermistor
 *
 * Copyright (c) 2013 Samsung Electronics Co., Ltd.
 * Minsung Kim <ms925.kim@samsung.com>
 */

#include <linux/fixp-arith.h>
#include <linux/hwmon.h>
#include <linux/iio/consumer.h>
#include <linux/iio/types.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/samsung/sec_class.h>
#include <linux/slab.h>

struct sec_therm_adc_table {
	int adc;
	int temperature;
};

struct sec_therm_info {
	struct iio_channel *chan;
	const char *name;
	int count;
	struct sec_therm_adc_table table[];
};

/* Samsung's userspace ABI reports tenths of a degree Celsius. */
static int convert_adc_to_temper(const struct sec_therm_info *info, int adc)
{
	const struct sec_therm_adc_table *table = info->table;
	int low = 0, high = info->count - 1;

	if (adc <= table[low].adc)
		return table[low].temperature;
	if (adc >= table[high].adc)
		return table[high].temperature;

	while (high - low > 1) {
		int mid = (low + high) / 2;

		if (adc < table[mid].adc)
			high = mid;
		else
			low = mid;
	}

	return fixp_linear_interpolate(table[low].adc, table[low].temperature,
				       table[high].adc, table[high].temperature, adc);
}

static ssize_t temperature_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct sec_therm_info *info = dev_get_drvdata(dev);
	int adc, ret;

	ret = iio_read_channel_processed(info->chan, &adc);
	if (ret < 0)
		return ret;

	return sysfs_emit(buf, "%d\n", convert_adc_to_temper(info, adc));
}
static DEVICE_ATTR_RO(temperature);

static ssize_t temp_adc_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct sec_therm_info *info = dev_get_drvdata(dev);
	int adc, ret;

	ret = iio_read_channel_processed(info->chan, &adc);
	if (ret < 0)
		return ret;

	return sysfs_emit(buf, "%d\n", adc);
}
static DEVICE_ATTR_RO(temp_adc);

static ssize_t name_show(struct device *dev,
			 struct device_attribute *attr, char *buf)
{
	struct sec_therm_info *info = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", info->name);
}
static DEVICE_ATTR_RO(name);

static struct attribute *sec_therm_hwmon_attrs[] = {
	&dev_attr_temperature.attr,
	&dev_attr_temp_adc.attr,
	NULL,
};
ATTRIBUTE_GROUPS(sec_therm_hwmon);

static struct attribute *sec_therm_attrs[] = {
	&dev_attr_name.attr,
	&dev_attr_temperature.attr,
	&dev_attr_temp_adc.attr,
	NULL,
};
ATTRIBUTE_GROUPS(sec_therm);

static void sec_therm_unregister(void *data)
{
	struct device *dev = data;

	sysfs_remove_groups(&dev->kobj, sec_therm_groups);
	sec_device_destroy(dev->devt);
}

static int sec_therm_probe(struct platform_device *pdev)
{
	static const char * const hwmon_names[] = { "ap", "wf", "pa" };
	struct device *dev = &pdev->dev, *sec_dev, *hwmon;
	struct device_node *np = dev->of_node;
	struct sec_therm_info *info;
	enum iio_chan_type type;
	int count, i, ret;
	u32 id;

	if (of_property_read_u32(np, "id", &id) || id >= ARRAY_SIZE(hwmon_names) ||
	    !of_property_read_bool(np, "use_iio_processed"))
		return -EINVAL;

	count = of_property_count_u32_elems(np, "adc_array");
	if (count < 2 || count != of_property_count_u32_elems(np, "temp_array"))
		return -EINVAL;

	info = devm_kzalloc(dev, struct_size(info, table, count), GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	if (of_property_read_string(np, "thermistor_name", &info->name))
		return -EINVAL;

	info->count = count;
	for (i = 0; i < count; i++) {
		u32 adc, temp;

		if (of_property_read_u32_index(np, "adc_array", i, &adc) ||
		    of_property_read_u32_index(np, "temp_array", i, &temp))
			return -EINVAL;

		info->table[i].adc = adc;
		info->table[i].temperature = (s32)temp;
		if (adc > INT_MAX || (i && adc <= info->table[i - 1].adc))
			return -EINVAL;
	}

	info->chan = devm_iio_channel_get(dev, NULL);
	if (IS_ERR(info->chan))
		return dev_err_probe(dev, PTR_ERR(info->chan), "missing ADC channel\n");

	ret = iio_get_channel_type(info->chan, &type);
	if (ret)
		return ret;
	if (type != IIO_VOLTAGE)
		return dev_err_probe(dev, -EINVAL, "expected calibrated voltage\n");

	hwmon = devm_hwmon_device_register_with_groups(dev, hwmon_names[id], info,
						       sec_therm_hwmon_groups);
	if (IS_ERR(hwmon))
		return PTR_ERR(hwmon);

	sec_dev = sec_device_create(info, info->name);
	if (IS_ERR(sec_dev))
		return PTR_ERR(sec_dev);

	ret = sysfs_create_groups(&sec_dev->kobj, sec_therm_groups);
	if (ret) {
		sec_device_destroy(sec_dev->devt);
		return ret;
	}

	return devm_add_action_or_reset(dev, sec_therm_unregister, sec_dev);
}

static const struct of_device_id sec_therm_match[] = {
	{ .compatible = "samsung,sec-thermistor" },
	{ }
};
MODULE_DEVICE_TABLE(of, sec_therm_match);

static struct platform_driver sec_therm_driver = {
	.probe = sec_therm_probe,
	.driver = {
		.name = "sec-thermistor",
		.of_match_table = sec_therm_match,
	},
};
module_platform_driver(sec_therm_driver);

MODULE_DESCRIPTION("SEC Thermistor Driver");
MODULE_AUTHOR("Minsung Kim <ms925.kim@samsung.com>");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:sec-thermistor");
