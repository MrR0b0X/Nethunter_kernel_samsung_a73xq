// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Galaxy A52s ET713 fingerprint sensor board controls.
 * Copyright (C) 2016 Samsung Electronics. All rights reserved.
 *
 * Adapted from Samsung's ET7xx driver, in its TrustZone configuration.
 * The trusted application retains ownership of the sensor's SPI bus.
 */

#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#define EGIS_IOC_MAGIC	'k'

#define FP_SENSOR_RESET		0x04
#define FP_POWER_CONTROL	0x05
#define FP_SET_SPI_CLOCK	0x06
#define FP_RESET_CONTROL	0x07
#define FP_DISABLE_SPI_CLOCK	0x10
#define FP_CPU_SPEEDUP		0x11
#define FP_SET_SENSOR_TYPE	0x14
#define FP_SPI_VALUE		0x1a
#define FP_MODEL_INFO		0x1f

/* Layout of the legacy EGIS_IOC_MESSAGE(1) passed by the Samsung HAL. */
struct egis_ioc_transfer {
	__aligned_u64 tx_buf;
	__aligned_u64 rx_buf;
	u32 len;
	u32 speed_hz;
	u16 delay_usecs;
	u8 bits_per_word;
	u8 cs_change;
	u8 opcode;
	u8 pad[3];
};

struct egis_ioc_transfer32 {
	u32 tx_buf;
	u32 rx_buf;
	u32 len;
	u32 speed_hz;
	u16 delay_usecs;
	u8 bits_per_word;
	u8 cs_change;
	u8 opcode;
	u8 pad[3];
};

struct et7xx {
	struct miscdevice misc;
	struct kref refs;
	struct mutex lock;
	struct gpio_desc *reset;
	struct regulator *supply;
	struct wakeup_source *spi_wake;
	struct device *sysfs_dev;
	bool powered;
	bool removed;
	u32 speed_hz;
	u32 reset_count;
	int sensor_type;
};

static struct class *fingerprint_class;

static int et7xx_reset(struct et7xx *sensor)
{
	int ret;

	ret = gpiod_set_value_cansleep(sensor->reset, 1);
	if (ret)
		return ret;
	usleep_range(1050, 1100);
	ret = gpiod_set_value_cansleep(sensor->reset, 0);
	if (!ret)
		sensor->reset_count++;
	return ret;
}

static int et7xx_power(struct et7xx *sensor, u32 on)
{
	int reset_ret, ret;

	if (on > 1)
		return -EINVAL;
	if (sensor->powered == on)
		return 0;

	if (!on) {
		reset_ret = gpiod_set_value_cansleep(sensor->reset, 1);
		ret = regulator_disable(sensor->supply);
		if (!ret)
			sensor->powered = false;
		return reset_ret ?: ret;
	}

	ret = regulator_enable(sensor->supply);
	if (ret)
		return ret;
	sensor->powered = true;
	usleep_range(2300, 2350);
	ret = gpiod_set_value_cansleep(sensor->reset, 0);
	if (ret) {
		if (!regulator_disable(sensor->supply))
			sensor->powered = false;
		return ret;
	}
	usleep_range(13100, 13200);
	return 0;
}

static int et7xx_copy_request(unsigned int cmd, void __user *arg,
			      struct egis_ioc_transfer *request)
{
	unsigned int size = _IOC_SIZE(cmd);

	if (_IOC_TYPE(cmd) != EGIS_IOC_MAGIC || _IOC_NR(cmd) ||
	    _IOC_DIR(cmd) != _IOC_WRITE)
		return -ENOTTY;

	if (in_compat_syscall() && size == sizeof(struct egis_ioc_transfer32)) {
		struct egis_ioc_transfer32 request32;

		if (copy_from_user(&request32, arg, sizeof(request32)))
			return -EFAULT;
		request->rx_buf = request32.rx_buf;
		request->len = request32.len;
		request->speed_hz = request32.speed_hz;
		request->opcode = request32.opcode;
		return 0;
	}

	if (!size || size % sizeof(*request))
		return -EINVAL;
	if (copy_from_user(request, arg, sizeof(*request)))
		return -EFAULT;
	return 0;
}

static long et7xx_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct et7xx *sensor = file->private_data;
	struct egis_ioc_transfer request = {};
	static const char model[10] = "A528";
	int type, ret;

	ret = et7xx_copy_request(cmd, (void __user *)arg, &request);
	if (ret)
		return ret;

	guard(mutex)(&sensor->lock);
	if (sensor->removed)
		return -ENODEV;

	switch (request.opcode) {
	case FP_SENSOR_RESET:
		return et7xx_reset(sensor);
	case FP_POWER_CONTROL:
		return et7xx_power(sensor, request.len);
	case FP_RESET_CONTROL:
		return gpiod_set_value_cansleep(sensor->reset, !request.len);
	case FP_SET_SPI_CLOCK:
		sensor->speed_hz = request.speed_hz;
		__pm_stay_awake(sensor->spi_wake);
		return 0;
	case FP_DISABLE_SPI_CLOCK:
		__pm_relax(sensor->spi_wake);
		return 0;
	case FP_SET_SENSOR_TYPE:
		type = (s32)request.len;
		if (type < -2)
			type = -1;
		if (type != -2 || sensor->sensor_type)
			sensor->sensor_type = type;
		return 0;
	case FP_MODEL_INFO:
		if (copy_to_user(u64_to_user_ptr(request.rx_buf), model, sizeof(model)))
			return -EFAULT;
		return 0;
	case FP_CPU_SPEEDUP:
	case FP_SPI_VALUE:
	case 0x16:
	case 0x17:
	case 0x19:
	case 0x1b:
	case 0x1c:
	case 0xa4:
	case 0xa5:
	case 0xa8:
		return 0;
	default:
		return -ENOTTY;
	}
}

static void et7xx_free(struct kref *refs)
{
	struct et7xx *sensor = container_of(refs, struct et7xx, refs);

	mutex_destroy(&sensor->lock);
	kfree(sensor);
}

static int et7xx_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct et7xx *sensor = container_of(misc, struct et7xx, misc);

	kref_get(&sensor->refs);
	file->private_data = sensor;
	return nonseekable_open(inode, file);
}

static int et7xx_release(struct inode *inode, struct file *file)
{
	struct et7xx *sensor = file->private_data;

	kref_put(&sensor->refs, et7xx_free);
	return 0;
}

static const struct file_operations et7xx_fops = {
	.owner = THIS_MODULE,
	.open = et7xx_open,
	.release = et7xx_release,
	.unlocked_ioctl = et7xx_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static ssize_t bfs_values_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct et7xx *sensor = dev_get_drvdata(dev);

	guard(mutex)(&sensor->lock);
	return sysfs_emit(buf, "\"FP_SPICLK\":\"%u\"\n", sensor->speed_hz);
}

static ssize_t type_check_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct et7xx *sensor = dev_get_drvdata(dev);

	guard(mutex)(&sensor->lock);
	return sysfs_emit(buf, "%d\n", sensor->sensor_type);
}

static ssize_t vendor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "EGISTEC\n");
}

static ssize_t name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "ET713\n");
}

static ssize_t adm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "1\n");
}

static ssize_t position_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "11.81,-0.02,9.10,9.10,14.80,14.80,12.00,12.00,5.00\n");
}

static ssize_t rb_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "547,-1,-1,FFFFFF\n");
}

static ssize_t resetcnt_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct et7xx *sensor = dev_get_drvdata(dev);

	guard(mutex)(&sensor->lock);
	return sysfs_emit(buf, "%u\n", sensor->reset_count);
}

static ssize_t resetcnt_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct et7xx *sensor = dev_get_drvdata(dev);

	guard(mutex)(&sensor->lock);
	if (sysfs_streq(buf, "c"))
		sensor->reset_count = 0;
	return count;
}

static DEVICE_ATTR_RO(bfs_values);
static DEVICE_ATTR_RO(type_check);
static DEVICE_ATTR_RO(vendor);
static DEVICE_ATTR_RO(name);
static DEVICE_ATTR_RO(adm);
static DEVICE_ATTR_RO(position);
static DEVICE_ATTR_RO(rb);
static DEVICE_ATTR_RW(resetcnt);

static struct attribute *et7xx_attrs[] = {
	&dev_attr_bfs_values.attr,
	&dev_attr_type_check.attr,
	&dev_attr_vendor.attr,
	&dev_attr_name.attr,
	&dev_attr_adm.attr,
	&dev_attr_position.attr,
	&dev_attr_rb.attr,
	&dev_attr_resetcnt.attr,
	NULL,
};
ATTRIBUTE_GROUPS(et7xx);

static int et7xx_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct et7xx *sensor;
	int ret;

	sensor = kzalloc_obj(*sensor);
	if (!sensor)
		return -ENOMEM;
	kref_init(&sensor->refs);
	mutex_init(&sensor->lock);
	sensor->speed_hz = 20000000;
	sensor->sensor_type = -1;

	sensor->supply = devm_regulator_get(dev, "vdd");
	if (IS_ERR(sensor->supply)) {
		ret = PTR_ERR(sensor->supply);
		goto free_sensor;
	}
	ret = regulator_set_load(sensor->supply, 100000);
	if (ret)
		goto free_sensor;

	sensor->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(sensor->reset)) {
		ret = PTR_ERR(sensor->reset);
		goto free_sensor;
	}

	sensor->spi_wake = wakeup_source_register(dev, "et7xx_wake_lock");
	if (!sensor->spi_wake) {
		ret = -ENOMEM;
		goto free_sensor;
	}

	sensor->sysfs_dev = device_create_with_groups(fingerprint_class, dev, 0, sensor,
						     et7xx_groups, "fingerprint");
	if (IS_ERR(sensor->sysfs_dev)) {
		ret = PTR_ERR(sensor->sysfs_dev);
		goto unregister_wake;
	}

	sensor->misc = (struct miscdevice) {
		.minor = MISC_DYNAMIC_MINOR,
		.name = "esfp0",
		.fops = &et7xx_fops,
		.parent = dev,
	};

	ret = misc_register(&sensor->misc);
	if (ret)
		goto unregister_sysfs;

	platform_set_drvdata(pdev, sensor);
	return 0;

unregister_sysfs:
	device_unregister(sensor->sysfs_dev);
unregister_wake:
	wakeup_source_unregister(sensor->spi_wake);
free_sensor:
	kref_put(&sensor->refs, et7xx_free);
	return dev_err_probe(dev, ret, "failed to initialize the fingerprint sensor\n");
}

static void et7xx_remove(struct platform_device *pdev)
{
	struct et7xx *sensor = platform_get_drvdata(pdev);

	misc_deregister(&sensor->misc);
	device_unregister(sensor->sysfs_dev);

	mutex_lock(&sensor->lock);
	sensor->removed = true;
	if (et7xx_power(sensor, 0))
		dev_warn(&pdev->dev, "failed to power off the fingerprint sensor\n");
	wakeup_source_unregister(sensor->spi_wake);
	mutex_unlock(&sensor->lock);
	kref_put(&sensor->refs, et7xx_free);
}

static const struct of_device_id et7xx_of_match[] = {
	{ .compatible = "etspi,et7xx" },
	{ }
};
MODULE_DEVICE_TABLE(of, et7xx_of_match);

static struct platform_driver et7xx_driver = {
	.probe = et7xx_probe,
	.remove = et7xx_remove,
	.driver = {
		.name = "et7xx",
		.of_match_table = et7xx_of_match,
	},
};

static int __init et7xx_init(void)
{
	int ret;

	fingerprint_class = class_create("fingerprint");
	if (IS_ERR(fingerprint_class))
		return PTR_ERR(fingerprint_class);
	ret = platform_driver_register(&et7xx_driver);
	if (ret)
		class_destroy(fingerprint_class);
	return ret;
}
module_init(et7xx_init);

static void __exit et7xx_exit(void)
{
	platform_driver_unregister(&et7xx_driver);
	class_destroy(fingerprint_class);
}
module_exit(et7xx_exit);

MODULE_DESCRIPTION("Egistec ET713 secure fingerprint sensor controls");
MODULE_LICENSE("GPL");
