// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Galaxy A52s, M52 and A73 fingerprint sensor board controls.
 * Copyright (C) 2016, 2018, 2020 Samsung Electronics. All rights reserved.
 *
 * Adapted from Samsung's ET7xx, ET5xx and GW9558X TrustZone drivers.
 * The trusted application retains ownership of the sensor's SPI bus.
 */

#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/poll.h>
#include <linux/property.h>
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
#define FP_POWER_CONTROL_ET5XX	0x18
#define FP_SENSOR_ORIENT	0x19
#define FP_SPI_VALUE		0x1a
#define FP_MODEL_INFO		0x1f
#define INT_TRIGGER_INIT	0xa4
#define INT_TRIGGER_CLOSE	0xa5
#define INT_TRIGGER_ABORT	0xa8

#define GF_IOC_MAGIC			'g'
#define GF_IOC_INIT			_IOR(GF_IOC_MAGIC, 0, u8)
#define GF_IOC_RESET			_IO(GF_IOC_MAGIC, 2)
#define GF_IOC_ENABLE_SPI_CLK		_IOW(GF_IOC_MAGIC, 5, u32)
#define GF_IOC_DISABLE_SPI_CLK		_IO(GF_IOC_MAGIC, 6)
#define GF_IOC_ENABLE_POWER		_IO(GF_IOC_MAGIC, 7)
#define GF_IOC_DISABLE_POWER		_IO(GF_IOC_MAGIC, 8)
#define GF_IOC_GET_FW_INFO		_IOR(GF_IOC_MAGIC, 11, u8)
#define GF_IOC_SET_SENSOR_TYPE		_IOW(GF_IOC_MAGIC, 18, u32)
#define GF_IOC_POWER_CONTROL		_IOW(GF_IOC_MAGIC, 19, u32)
#define GF_IOC_SPEEDUP			_IOW(GF_IOC_MAGIC, 20, u32)
#define GF_MODEL_INFO			_IOR(GF_IOC_MAGIC, 23, u32)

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

struct etspi_variant {
	const char *chip;
	const char *position;
	const char *rgb;
	char model[10];
	u32 spi_hz;
	u8 orientation;
	bool has_irq;
	bool goodix;
};

struct etspi {
	struct miscdevice misc;
	struct kref refs;
	struct mutex lock;
	const struct etspi_variant *variant;
	struct gpio_desc *reset;
	struct regulator *supply;
	struct wakeup_source *spi_wake;
	struct device *sysfs_dev;
	struct pinctrl *pinctrl;
	struct pinctrl_state *irq_active;
	struct pinctrl_state *irq_sleep;
	wait_queue_head_t irq_wait;
	atomic_t interrupt_count;
	atomic_t finger_on;
	int irq;
	bool irq_requested;
	bool irq_wake;
	bool powered;
	bool removed;
	u32 speed_hz;
	u32 reset_count;
	int sensor_type;
};

static struct class *fingerprint_class;

static int etspi_reset(struct etspi *sensor)
{
	int ret;

	ret = gpiod_set_value_cansleep(sensor->reset, 1);
	if (ret)
		return ret;
	if (sensor->variant->goodix)
		usleep_range(3000, 3050);
	else
		usleep_range(1050, 1100);
	ret = gpiod_set_value_cansleep(sensor->reset, 0);
	if (!ret)
		sensor->reset_count++;
	return ret;
}

static int etspi_power_off(struct etspi *sensor)
{
	int pin_ret = 0, reset_ret, ret;

	reset_ret = gpiod_set_value_cansleep(sensor->reset, 1);
	if (sensor->variant->goodix)
		usleep_range(11000, 11050);
	ret = regulator_disable(sensor->supply);
	if (!ret)
		sensor->powered = false;
	if (sensor->pinctrl)
		pin_ret = pinctrl_select_state(sensor->pinctrl, sensor->irq_sleep);
	return reset_ret ?: (ret ?: pin_ret);
}

static int etspi_power(struct etspi *sensor, u32 on)
{
	int ret;

	if (on > 1)
		return -EINVAL;
	if (sensor->powered == on)
		return 0;

	if (!on)
		return etspi_power_off(sensor);

	ret = regulator_enable(sensor->supply);
	if (ret)
		return ret;
	sensor->powered = true;
	if (sensor->pinctrl) {
		ret = pinctrl_select_state(sensor->pinctrl, sensor->irq_active);
		if (ret)
			goto disable_regulator;
		usleep_range(1600, 1650);
	} else if (sensor->variant->goodix) {
		usleep_range(11000, 11050);
	} else {
		usleep_range(2300, 2350);
	}
	ret = gpiod_set_value_cansleep(sensor->reset, 0);
	if (ret)
		goto disable_regulator;
	if (sensor->pinctrl)
		usleep_range(12000, 12050);
	else if (!sensor->variant->goodix)
		usleep_range(13100, 13200);
	return 0;

disable_regulator:
	etspi_power_off(sensor);
	return ret;
}

static irqreturn_t etspi_irq_handler(int irq, void *data)
{
	struct etspi *sensor = data;

	disable_irq_nosync(irq);
	atomic_inc(&sensor->interrupt_count);
	atomic_set(&sensor->finger_on, 1);
	pm_wakeup_event(sensor->misc.parent, 1000);
	wake_up_interruptible(&sensor->irq_wait);
	return IRQ_HANDLED;
}

static int etspi_irq_start(struct etspi *sensor, u8 flags)
{
	int ret;

	if (flags & ~IRQF_TRIGGER_MASK)
		return -EINVAL;
	atomic_set(&sensor->finger_on, 0);
	if (sensor->irq_requested)
		return 0;

	ret = request_irq(sensor->irq, etspi_irq_handler, flags, "et5xx_irq", sensor);
	if (ret)
		return ret;
	sensor->irq_requested = true;
	sensor->irq_wake = !enable_irq_wake(sensor->irq);
	return 0;
}

static void etspi_irq_stop(struct etspi *sensor)
{
	if (sensor->irq_requested) {
		if (sensor->irq_wake)
			disable_irq_wake(sensor->irq);
		free_irq(sensor->irq, sensor);
		sensor->irq_requested = false;
	}
	atomic_set(&sensor->finger_on, 0);
}

static int etspi_copy_request(unsigned int cmd, void __user *arg,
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
		memcpy(request->pad, request32.pad, sizeof(request->pad));
		return 0;
	}

	if (!size || size % sizeof(*request))
		return -EINVAL;
	if (copy_from_user(request, arg, sizeof(*request)))
		return -EFAULT;
	return 0;
}

static void etspi_set_sensor_type(struct etspi *sensor, int type)
{
	if (type < -2)
		type = -1;
	if (type != -2 || sensor->sensor_type)
		sensor->sensor_type = type;
}

static long gw9558_ioctl(struct etspi *sensor, unsigned int cmd, void __user *arg)
{
	u32 value;

	switch (cmd) {
	case GF_IOC_INIT:
		return put_user(0, (u8 __user *)arg);
	case GF_IOC_RESET:
		return etspi_reset(sensor);
	case GF_IOC_ENABLE_SPI_CLK:
		if (get_user(value, (u32 __user *)arg))
			return -EFAULT;
		__pm_stay_awake(sensor->spi_wake);
		return 0;
	case GF_IOC_DISABLE_SPI_CLK:
		__pm_relax(sensor->spi_wake);
		return 0;
	case GF_IOC_ENABLE_POWER:
		return etspi_power(sensor, 1);
	case GF_IOC_DISABLE_POWER:
		return etspi_power(sensor, 0);
	case GF_IOC_GET_FW_INFO:
		return put_user(1, (u8 __user *)arg);
	case GF_IOC_SET_SENSOR_TYPE:
		if (get_user(value, (u32 __user *)arg))
			return -EFAULT;
		etspi_set_sensor_type(sensor, (s32)value);
		return 0;
	case GF_IOC_POWER_CONTROL:
		if (get_user(value, (u32 __user *)arg))
			return -EFAULT;
		return etspi_power(sensor, value);
	case GF_IOC_SPEEDUP:
		return get_user(value, (u32 __user *)arg);
	case GF_MODEL_INFO:
		if (copy_to_user(arg, sensor->variant->model, sizeof(sensor->variant->model)))
			return -EFAULT;
		return 0;
	case _IO(GF_IOC_MAGIC, 1):
	case _IO(GF_IOC_MAGIC, 3):
	case _IO(GF_IOC_MAGIC, 4):
	case _IO(GF_IOC_MAGIC, 10):
	case _IO(GF_IOC_MAGIC, 12):
	case _IOW(GF_IOC_MAGIC, 21, u32):
	case _IOR(GF_IOC_MAGIC, 22, u32):
		return 0;
	default:
		return -ENOTTY;
	}
}

static long etspi_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct etspi *sensor = file->private_data;
	struct egis_ioc_transfer request = {};
	u8 __user *reply;
	int ret;

	guard(mutex)(&sensor->lock);
	if (sensor->removed)
		return -ENODEV;
	if (sensor->variant->goodix)
		return gw9558_ioctl(sensor, cmd, (void __user *)arg);

	ret = etspi_copy_request(cmd, (void __user *)arg, &request);
	if (ret)
		return ret;

	switch (request.opcode) {
	case FP_SENSOR_RESET:
		return etspi_reset(sensor);
	case FP_POWER_CONTROL:
		return etspi_power(sensor, request.len);
	case FP_POWER_CONTROL_ET5XX:
		return sensor->variant->has_irq ? etspi_power(sensor, request.len) : -ENOTTY;
	case FP_RESET_CONTROL:
		if (sensor->variant->has_irq)
			return 0;
		return gpiod_set_value_cansleep(sensor->reset, !request.len);
	case FP_SET_SPI_CLOCK:
		sensor->speed_hz = request.speed_hz;
		__pm_stay_awake(sensor->spi_wake);
		return 0;
	case FP_DISABLE_SPI_CLOCK:
		__pm_relax(sensor->spi_wake);
		return 0;
	case FP_SET_SENSOR_TYPE:
		etspi_set_sensor_type(sensor, (s32)request.len);
		return 0;
	case FP_MODEL_INFO:
		if (sensor->variant->has_irq)
			return -ENOTTY;
		if (copy_to_user(u64_to_user_ptr(request.rx_buf), sensor->variant->model,
				 sizeof(sensor->variant->model)))
			return -EFAULT;
		return 0;
	case FP_SENSOR_ORIENT:
		if (!sensor->variant->has_irq)
			return 0;
		reply = u64_to_user_ptr(request.rx_buf);
		return put_user(sensor->variant->orientation, reply);
	case INT_TRIGGER_INIT:
		return sensor->variant->has_irq ? etspi_irq_start(sensor, request.pad[0]) : 0;
	case INT_TRIGGER_CLOSE:
		if (sensor->variant->has_irq)
			etspi_irq_stop(sensor);
		return 0;
	case INT_TRIGGER_ABORT:
		if (sensor->variant->has_irq) {
			atomic_set(&sensor->finger_on, 1);
			wake_up_interruptible(&sensor->irq_wait);
		}
		return 0;
	case FP_CPU_SPEEDUP:
	case FP_SPI_VALUE:
	case 0x16:
	case 0x17:
	case 0x1b:
	case 0x1c:
		return 0;
	default:
		return -ENOTTY;
	}
}

static void etspi_free(struct kref *refs)
{
	struct etspi *sensor = container_of(refs, struct etspi, refs);

	mutex_destroy(&sensor->lock);
	kfree(sensor);
}

static int etspi_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct etspi *sensor = container_of(misc, struct etspi, misc);

	kref_get(&sensor->refs);
	file->private_data = sensor;
	return nonseekable_open(inode, file);
}

static int etspi_release(struct inode *inode, struct file *file)
{
	struct etspi *sensor = file->private_data;

	kref_put(&sensor->refs, etspi_free);
	return 0;
}

static ssize_t etspi_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
	struct etspi *sensor = file->private_data;

	return sensor->variant->goodix ? -EFAULT : 0;
}

static ssize_t etspi_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	struct etspi *sensor = file->private_data;

	return sensor->variant->goodix ? -EFAULT : 0;
}

static __poll_t etspi_poll(struct file *file, poll_table *wait)
{
	struct etspi *sensor = file->private_data;

	if (!sensor->variant->has_irq)
		return DEFAULT_POLLMASK;
	poll_wait(file, &sensor->irq_wait, wait);
	if (READ_ONCE(sensor->removed))
		return EPOLLHUP | EPOLLERR;
	if (atomic_xchg(&sensor->finger_on, 0))
		return EPOLLIN | EPOLLRDNORM;
	return 0;
}

static const struct file_operations etspi_fops = {
	.owner = THIS_MODULE,
	.open = etspi_open,
	.release = etspi_release,
	.read = etspi_read,
	.write = etspi_write,
	.poll = etspi_poll,
	.unlocked_ioctl = etspi_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static ssize_t bfs_values_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct etspi *sensor = dev_get_drvdata(dev);

	guard(mutex)(&sensor->lock);
	return sysfs_emit(buf, "\"FP_SPICLK\":\"%u\"\n", sensor->speed_hz);
}

static ssize_t type_check_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct etspi *sensor = dev_get_drvdata(dev);

	guard(mutex)(&sensor->lock);
	return sysfs_emit(buf, "%d\n", sensor->sensor_type);
}

static ssize_t vendor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct etspi *sensor = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", sensor->variant->goodix ? "GOODIX" : "EGISTEC");
}

static ssize_t name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct etspi *sensor = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", sensor->variant->chip);
}

static ssize_t adm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "1\n");
}

static ssize_t position_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct etspi *sensor = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", sensor->variant->position);
}

static ssize_t rb_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct etspi *sensor = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", sensor->variant->rgb);
}

static ssize_t resetcnt_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct etspi *sensor = dev_get_drvdata(dev);

	guard(mutex)(&sensor->lock);
	return sysfs_emit(buf, "%u\n", sensor->reset_count);
}

static ssize_t resetcnt_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct etspi *sensor = dev_get_drvdata(dev);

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

static ssize_t intcnt_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct etspi *sensor = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", atomic_read(&sensor->interrupt_count));
}

static ssize_t intcnt_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct etspi *sensor = dev_get_drvdata(dev);

	if (sysfs_streq(buf, "c"))
		atomic_set(&sensor->interrupt_count, 0);
	return count;
}
static DEVICE_ATTR_RW(intcnt);

static struct attribute *etspi_attrs[] = {
	&dev_attr_bfs_values.attr,
	&dev_attr_type_check.attr,
	&dev_attr_vendor.attr,
	&dev_attr_name.attr,
	&dev_attr_adm.attr,
	&dev_attr_position.attr,
	&dev_attr_rb.attr,
	&dev_attr_resetcnt.attr,
	&dev_attr_intcnt.attr,
	NULL,
};

static umode_t etspi_attr_visible(struct kobject *kobj, struct attribute *attr, int index)
{
	struct etspi *sensor = dev_get_drvdata(kobj_to_dev(kobj));

	if (attr == &dev_attr_intcnt.attr && !sensor->variant->has_irq)
		return 0;
	if ((attr == &dev_attr_position.attr || attr == &dev_attr_rb.attr) &&
	    sensor->variant->has_irq)
		return 0;
	return attr->mode;
}

static const struct attribute_group etspi_group = {
	.attrs = etspi_attrs,
	.is_visible = etspi_attr_visible,
};

static const struct attribute_group *etspi_groups[] = { &etspi_group, NULL };

static int etspi_irq_init(struct device *dev, struct etspi *sensor)
{
	struct gpio_desc *gpio;
	int ret;

	init_waitqueue_head(&sensor->irq_wait);
	gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(gpio))
		return PTR_ERR(gpio);
	sensor->irq = gpiod_to_irq(gpio);
	if (sensor->irq < 0)
		return sensor->irq;
	sensor->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(sensor->pinctrl))
		return PTR_ERR(sensor->pinctrl);
	sensor->irq_active = pinctrl_lookup_state(sensor->pinctrl, "active");
	if (IS_ERR(sensor->irq_active))
		return PTR_ERR(sensor->irq_active);
	sensor->irq_sleep = pinctrl_lookup_state(sensor->pinctrl, "sleep");
	if (IS_ERR(sensor->irq_sleep))
		return PTR_ERR(sensor->irq_sleep);
	ret = pinctrl_select_state(sensor->pinctrl, sensor->irq_sleep);
	if (ret)
		return ret;
	return devm_device_init_wakeup(dev);
}

static int etspi_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct etspi_variant *variant;
	struct etspi *sensor;
	int ret;

	variant = device_get_match_data(dev);
	if (!variant)
		return -ENODEV;

	sensor = kzalloc_obj(*sensor);
	if (!sensor)
		return -ENOMEM;
	kref_init(&sensor->refs);
	mutex_init(&sensor->lock);
	sensor->variant = variant;
	sensor->speed_hz = sensor->variant->spi_hz;
	sensor->sensor_type = -1;

	sensor->supply = devm_regulator_get(dev, "vdd");
	if (IS_ERR(sensor->supply)) {
		ret = PTR_ERR(sensor->supply);
		goto free_sensor;
	}
	if (!variant->has_irq && !variant->goodix) {
		ret = regulator_set_load(sensor->supply, 100000);
		if (ret)
			goto free_sensor;
	}

	sensor->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(sensor->reset)) {
		ret = PTR_ERR(sensor->reset);
		goto free_sensor;
	}

	if (sensor->variant->has_irq) {
		ret = etspi_irq_init(dev, sensor);
		if (ret)
			goto free_sensor;
	}

	sensor->spi_wake = wakeup_source_register(dev, dev_name(dev));
	if (!sensor->spi_wake) {
		ret = -ENOMEM;
		goto free_sensor;
	}

	sensor->sysfs_dev = device_create_with_groups(fingerprint_class, dev, 0, sensor,
						     etspi_groups, "fingerprint");
	if (IS_ERR(sensor->sysfs_dev)) {
		ret = PTR_ERR(sensor->sysfs_dev);
		goto unregister_wake;
	}

	sensor->misc = (struct miscdevice) {
		.minor = MISC_DYNAMIC_MINOR,
		.name = variant->goodix ? "goodix_fp" : "esfp0",
		.fops = &etspi_fops,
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
	kref_put(&sensor->refs, etspi_free);
	return dev_err_probe(dev, ret, "failed to initialize the fingerprint sensor\n");
}

static void etspi_remove(struct platform_device *pdev)
{
	struct etspi *sensor = platform_get_drvdata(pdev);

	misc_deregister(&sensor->misc);
	device_unregister(sensor->sysfs_dev);

	mutex_lock(&sensor->lock);
	WRITE_ONCE(sensor->removed, true);
	if (sensor->variant->has_irq) {
		etspi_irq_stop(sensor);
		wake_up_interruptible(&sensor->irq_wait);
	}
	if (etspi_power(sensor, 0))
		dev_warn(&pdev->dev, "failed to power off the fingerprint sensor\n");
	wakeup_source_unregister(sensor->spi_wake);
	mutex_unlock(&sensor->lock);
	kref_put(&sensor->refs, etspi_free);
}

static const struct etspi_variant et713 __maybe_unused = {
	.chip = "ET713",
	.position = "11.81,-0.02,9.10,9.10,14.80,14.80,12.00,12.00,5.00",
	.rgb = "547,-1,-1,FFFFFF",
	.model = "A528",
	.spi_hz = 20000000,
};

static const struct etspi_variant et523 __maybe_unused = {
	.chip = "ET523",
	.spi_hz = 12500000,
	.orientation = 2,
	.has_irq = true,
};

static const struct etspi_variant gw9558 __maybe_unused = {
	.chip = "GW9558",
	.position = "10.38,0.00,9.10,9.10,14.80,14.80,12.00,12.00,5.00",
	.rgb = "800,235,-1,EFEFEF,999999",
	.model = "A736",
	.spi_hz = 25000000,
	.goodix = true,
};

static const struct of_device_id etspi_of_match[] = {
#if IS_ENABLED(CONFIG_SENSORS_ET7XX)
	{ .compatible = "etspi,et7xx", .data = &et713 },
#endif
#if IS_ENABLED(CONFIG_SENSORS_ET5XX)
	{ .compatible = "etspi,et5xx", .data = &et523 },
#endif
#if IS_ENABLED(CONFIG_SENSORS_GW9558X)
	{ .compatible = "goodix,gw9558x", .data = &gw9558 },
#endif
	{ }
};
MODULE_DEVICE_TABLE(of, etspi_of_match);

static struct platform_driver etspi_driver = {
	.probe = etspi_probe,
	.remove = etspi_remove,
	.driver = {
		.name = "samsung-secure-fingerprint",
		.of_match_table = etspi_of_match,
	},
};

static int __init etspi_init(void)
{
	int ret;

	fingerprint_class = class_create("fingerprint");
	if (IS_ERR(fingerprint_class))
		return PTR_ERR(fingerprint_class);
	ret = platform_driver_register(&etspi_driver);
	if (ret)
		class_destroy(fingerprint_class);
	return ret;
}
module_init(etspi_init);

static void __exit etspi_exit(void)
{
	platform_driver_unregister(&etspi_driver);
	class_destroy(fingerprint_class);
}
module_exit(etspi_exit);

MODULE_DESCRIPTION("Samsung secure fingerprint sensor controls");
MODULE_LICENSE("GPL");
