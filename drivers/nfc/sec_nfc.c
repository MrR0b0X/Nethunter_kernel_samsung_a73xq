// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Samsung NFC N2 controller.
 * Copyright (C) 2013 Samsung Electronics Co., Ltd.
 * Woonki Lee <woonki84.lee@samsung.com>
 * Heejae Kim <heejae12.kim@samsung.com>
 *
 * PN547 power controls and transport from the Samsung SN100U driver.
 * Copyright (C) 2013-2020 NXP Semiconductors.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/ioctl.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_device.h>
#include <linux/pm_wakeup.h>
#include <linux/poll.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#define SEC_NFC_DRIVER_NAME	"sec-nfc"
#define SEC_NFC_MSG_MAX_SIZE	(256 + 4)
#define SEC_NFC_VEN_WAIT_MS	20
#define SEC_NFC_READ_TIMES	2
#define SEC_NFC_SKIP		(-1)

#define SEC_NFC_MAGIC		'S'
#define SEC_NFC_SET_MODE	_IOW(SEC_NFC_MAGIC, 1, unsigned int)
#define SEC_NFC_SLEEP		_IOW(SEC_NFC_MAGIC, 2, unsigned int)
#define SEC_NFC_WAKEUP		_IOW(SEC_NFC_MAGIC, 3, unsigned int)
#define SEC_NFC_SET_NPT_MODE	_IOW(SEC_NFC_MAGIC, 4, unsigned int)
#define SEC_NFC_DEBUG		_IO(SEC_NFC_MAGIC, 99)
#define SEC_NFC_NPT_CMD_ON	0x7e
#define SEC_NFC_NPT_CMD_OFF	0x7f

#define PN547_DRIVER_NAME	"pn547"
#define PN547_MAX_BUFFER_SIZE	554
#define PN547_MAGIC		0xe9
#define PN547_SET_PWR		_IOW(PN547_MAGIC, 0x01, u64)
#define PN547_GET_IRQ_STATE	_IOW(PN547_MAGIC, 0x0c, u64)

enum pn547_power_command {
	PN547_POWER_OFF,
	PN547_POWER_ON,
	PN547_POWER_FW_DOWNLOAD,
	PN547_CANCEL_READ,
	PN547_FIRMWARE_HIGH,
	PN547_POWER_RESET,
	PN547_FIRMWARE_LOW,
};

enum sec_nfc_mode {
	SEC_NFC_MODE_OFF,
	SEC_NFC_MODE_FIRMWARE,
	SEC_NFC_MODE_BOOTLOADER,
	SEC_NFC_MODE_COUNT,
};

struct sec_nfc_info {
	struct miscdevice miscdev;
	struct i2c_client *client;
	struct gpio_desc *ven;
	struct gpio_desc *firm;
	struct gpio_desc *irq_gpio;
	struct gpio_desc *clk_req;
	struct clk *clk;
	struct wakeup_source *host_wake;
	struct kref ref;
	struct mutex mutex;
	wait_queue_head_t read_wait;
	enum sec_nfc_mode mode;
	int read_irq;
	unsigned int read_epoch;
	int read_error;
	bool clk_on;
	bool pn547;
	bool irq_armed;
	bool data_irq_wake;
	bool open;
	bool removed;
	u8 buf[PN547_MAX_BUFFER_SIZE];
};

static void sec_nfc_free(struct kref *ref)
{
	struct sec_nfc_info *info = container_of(ref, struct sec_nfc_info, ref);

	kfree(info);
}

static void sec_nfc_put(void *data)
{
	struct sec_nfc_info *info = data;

	kref_put(&info->ref, sec_nfc_free);
}

static void sec_nfc_status(struct sec_nfc_info *info)
{
	dev_dbg(&info->client->dev, "ven=%d firm=%d irq=%d mode=%d\n",
		gpiod_get_value_cansleep(info->ven),
		gpiod_get_value_cansleep(info->firm),
		gpiod_get_value_cansleep(info->irq_gpio), info->mode);
}

static void sec_nfc_set_clock(struct sec_nfc_info *info, bool on)
{
	if (!info->clk || info->clk_on == on)
		return;

	if (on) {
		int ret = clk_prepare_enable(info->clk);

		if (ret) {
			dev_err_ratelimited(&info->client->dev, "NFC clock failed: %d\n", ret);
			return;
		}
	} else {
		clk_disable_unprepare(info->clk);
	}
	info->clk_on = on;
}

static void sec_nfc_set_irq_wake(struct sec_nfc_info *info, bool on)
{
	int ret;

	if (info->data_irq_wake == on || (on && !device_may_wakeup(&info->client->dev)))
		return;

	ret = irq_set_irq_wake(info->client->irq, on);
	if (!ret)
		info->data_irq_wake = on;
	else
		dev_dbg(&info->client->dev, "data IRQ wake failed: %d\n", ret);
}

static void pn547_disarm_irq(struct sec_nfc_info *info)
{
	if (!info->irq_armed)
		return;

	disable_irq_nosync(info->client->irq);
	info->irq_armed = false;
}

static void pn547_end_read(struct sec_nfc_info *info, int error)
{
	pn547_disarm_irq(info);
	info->read_error = error;
	info->read_epoch++;
	wake_up_interruptible(&info->read_wait);
}

static irqreturn_t pn547_irq_thread(int irq, void *data)
{
	struct sec_nfc_info *info = data;

	mutex_lock(&info->mutex);
	pn547_disarm_irq(info);
	if (!info->removed) {
		pm_wakeup_event(&info->client->dev, 2000);
		wake_up_interruptible(&info->read_wait);
	}
	mutex_unlock(&info->mutex);

	return IRQ_HANDLED;
}

static irqreturn_t sec_nfc_irq_thread(int irq, void *data)
{
	struct sec_nfc_info *info = data;

	mutex_lock(&info->mutex);
	/* Stock ignores interrupts during power switching until the first write. */
	if (!info->removed && info->mode != SEC_NFC_MODE_OFF &&
	    info->read_irq != SEC_NFC_SKIP &&
	    gpiod_get_value_cansleep(info->irq_gpio) > 0) {
		if (info->read_irq <= INT_MAX - SEC_NFC_READ_TIMES)
			info->read_irq += SEC_NFC_READ_TIMES;
		wake_up_interruptible(&info->read_wait);
		pm_wakeup_event(&info->client->dev, 2000);
	}
	mutex_unlock(&info->mutex);

	return IRQ_HANDLED;
}

static irqreturn_t sec_nfc_clk_irq_thread(int irq, void *data)
{
	struct sec_nfc_info *info = data;

	mutex_lock(&info->mutex);
	if (!info->removed) {
		if (info->mode != SEC_NFC_MODE_OFF && info->clk)
			sec_nfc_set_clock(info, gpiod_get_value_cansleep(info->clk_req) > 0);
		pm_wakeup_event(&info->client->dev, 2000);
	}
	mutex_unlock(&info->mutex);

	return IRQ_HANDLED;
}

static int sec_nfc_set_mode(struct sec_nfc_info *info, enum sec_nfc_mode mode)
{
	int retry;

	if (info->mode == mode)
		return 0;

	info->read_irq = SEC_NFC_SKIP;
	sec_nfc_set_irq_wake(info, false);
	sec_nfc_set_clock(info, false);
	__pm_relax(info->host_wake);

	for (retry = 0; retry < 4; retry++) {
		gpiod_set_value_cansleep(info->ven, 0);
		gpiod_set_value_cansleep(info->firm, mode == SEC_NFC_MODE_BOOTLOADER);
		if (mode == SEC_NFC_MODE_OFF) {
			info->mode = mode;
			wake_up_interruptible(&info->read_wait);
			return 0;
		}

		msleep(SEC_NFC_VEN_WAIT_MS);
		gpiod_set_value_cansleep(info->ven, 1);
		fsleep(SEC_NFC_VEN_WAIT_MS * 500);
		if (gpiod_get_value_cansleep(info->ven) > 0 &&
		    gpiod_get_value_cansleep(info->firm) == (mode == SEC_NFC_MODE_BOOTLOADER)) {
			info->mode = mode;
			if (info->clk_req)
				sec_nfc_set_clock(info, gpiod_get_value_cansleep(info->clk_req) > 0);
			sec_nfc_set_irq_wake(info, true);
			return 0;
		}
	}

	gpiod_set_value_cansleep(info->ven, 0);
	gpiod_set_value_cansleep(info->firm, 0);
	info->mode = SEC_NFC_MODE_OFF;
	wake_up_interruptible(&info->read_wait);
	return -EIO;
}

static ssize_t sec_nfc_read(struct file *file, char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct sec_nfc_info *info = container_of(file->private_data, struct sec_nfc_info, miscdev);
	int ret = 0;

	if (count > SEC_NFC_MSG_MAX_SIZE)
		return -EINVAL;

	mutex_lock(&info->mutex);
	if (info->removed || info->mode == SEC_NFC_MODE_OFF) {
		ret = -ENODEV;
		goto out;
	}

	/* A stock zero-length read consumes one of the pending read phases. */
	if (!count) {
		if (info->read_irq > 0)
			info->read_irq--;
		goto out;
	}

	if (info->read_irq == 0 && (file->f_flags & O_NONBLOCK)) {
		ret = -EAGAIN;
		goto out;
	}

	ret = i2c_master_recv(info->client, info->buf, count);
	if (ret != count) {
		info->read_irq = 0;
		if (ret == -EREMOTEIO)
			ret = -ERESTART;
		else if (ret >= 0 && copy_to_user(buf, info->buf, ret))
			ret = -EFAULT;
		goto out;
	}

	if (info->read_irq > 0)
		info->read_irq--;
	if (info->read_irq >= SEC_NFC_READ_TIMES)
		wake_up_interruptible(&info->read_wait);

	if (copy_to_user(buf, info->buf, ret))
		ret = -EFAULT;

out:
	mutex_unlock(&info->mutex);
	return ret;
}

static ssize_t sec_nfc_write(struct file *file, const char __user *buf,
			     size_t count, loff_t *ppos)
{
	struct sec_nfc_info *info = container_of(file->private_data, struct sec_nfc_info, miscdev);
	int ret;

	if (count > SEC_NFC_MSG_MAX_SIZE)
		return -EINVAL;

	mutex_lock(&info->mutex);
	if (info->removed || info->mode == SEC_NFC_MODE_OFF) {
		ret = -ENODEV;
		goto out;
	}

	if (copy_from_user(info->buf, buf, count)) {
		ret = -EFAULT;
		goto out;
	}

	ret = i2c_master_send(info->client, info->buf, count);
	if (info->read_irq == SEC_NFC_SKIP)
		info->read_irq = 0;
	if (ret == -EREMOTEIO)
		ret = -ERESTART;
	else if (ret >= 0 && ret != count)
		ret = -EREMOTEIO;

out:
	mutex_unlock(&info->mutex);
	return ret;
}

static __poll_t sec_nfc_poll(struct file *file, poll_table *wait)
{
	struct sec_nfc_info *info = container_of(file->private_data, struct sec_nfc_info, miscdev);
	__poll_t mask = 0;

	poll_wait(file, &info->read_wait, wait);
	mutex_lock(&info->mutex);
	if (info->removed)
		mask = EPOLLHUP | EPOLLERR;
	else if (info->mode == SEC_NFC_MODE_OFF)
		mask = EPOLLERR;
	else if (info->read_irq >= SEC_NFC_READ_TIMES)
		mask = EPOLLIN | EPOLLRDNORM;
	mutex_unlock(&info->mutex);

	return mask;
}

static long sec_nfc_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct sec_nfc_info *info = container_of(file->private_data, struct sec_nfc_info, miscdev);
	unsigned int mode = arg;
	int ret = 0;

	mutex_lock(&info->mutex);
	if (info->removed) {
		ret = -ENODEV;
		goto out;
	}

	switch (cmd) {
	case SEC_NFC_SET_MODE:
		ret = mode >= SEC_NFC_MODE_COUNT ? -EFAULT : sec_nfc_set_mode(info, mode);
		break;
	case SEC_NFC_SLEEP:
	case SEC_NFC_WAKEUP:
		if (info->mode == SEC_NFC_MODE_BOOTLOADER)
			break;
		gpiod_set_value_cansleep(info->firm, cmd == SEC_NFC_WAKEUP);
		if (cmd == SEC_NFC_WAKEUP)
			__pm_stay_awake(info->host_wake);
		else
			__pm_relax(info->host_wake);
		break;
	case SEC_NFC_SET_NPT_MODE:
		if (mode == SEC_NFC_NPT_CMD_ON) {
			gpiod_set_value_cansleep(info->ven, 1);
			msleep(SEC_NFC_VEN_WAIT_MS);
			gpiod_set_value_cansleep(info->firm, 1);
			info->read_irq = SEC_NFC_SKIP;
			info->mode = SEC_NFC_MODE_FIRMWARE;
			sec_nfc_set_irq_wake(info, true);
		} else if (mode == SEC_NFC_NPT_CMD_OFF) {
			ret = sec_nfc_set_mode(info, SEC_NFC_MODE_OFF);
		}
		break;
	case SEC_NFC_DEBUG:
		sec_nfc_status(info);
		break;
	default:
		ret = -ENOIOCTLCMD;
		break;
	}

out:
	mutex_unlock(&info->mutex);
	return ret;
}

static int sec_nfc_open(struct inode *inode, struct file *file)
{
	struct sec_nfc_info *info = container_of(file->private_data, struct sec_nfc_info, miscdev);
	int ret = 0;

	mutex_lock(&info->mutex);
	if (info->removed)
		ret = -ENODEV;
	else if (info->open)
		ret = -EBUSY;
	else {
		kref_get(&info->ref);
		info->open = true;
	}
	mutex_unlock(&info->mutex);

	return ret;
}

static int sec_nfc_release(struct inode *inode, struct file *file)
{
	struct sec_nfc_info *info = container_of(file->private_data, struct sec_nfc_info, miscdev);

	mutex_lock(&info->mutex);
	info->open = false;
	if (!info->removed)
		sec_nfc_set_mode(info, SEC_NFC_MODE_OFF);
	mutex_unlock(&info->mutex);
	sec_nfc_put(info);

	return 0;
}

static ssize_t pn547_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
	struct sec_nfc_info *info = container_of(file->private_data, struct sec_nfc_info, miscdev);
	unsigned int epoch;
	int ret;

	if (!count)
		return 0;

	count = min_t(size_t, count, PN547_MAX_BUFFER_SIZE);
	mutex_lock(&info->mutex);
	epoch = info->read_epoch;

	for (;;) {
		if (info->removed) {
			ret = -ENODEV;
			goto out;
		}

		if (epoch != info->read_epoch) {
			ret = info->read_error;
			goto out;
		}

		if (info->mode == SEC_NFC_MODE_OFF) {
			ret = -ENODEV;
			goto out;
		}

		ret = gpiod_get_value_cansleep(info->irq_gpio);
		if (ret < 0)
			goto out;
		if (ret)
			break;
		if (file->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out;
		}

		if (!info->irq_armed) {
			info->irq_armed = true;
			enable_irq(info->client->irq);
		}
		mutex_unlock(&info->mutex);
		ret = wait_event_interruptible(info->read_wait,
					       !READ_ONCE(info->irq_armed) ||
					       READ_ONCE(info->read_epoch) != epoch);
		mutex_lock(&info->mutex);
		if (ret) {
			pn547_disarm_irq(info);
			goto out;
		}
	}

	pn547_disarm_irq(info);
	ret = i2c_master_recv(info->client, info->buf, count);
	if (ret > (int)count)
		ret = -EIO;
	else if (ret > 0 && copy_to_user(buf, info->buf, ret))
		ret = -EFAULT;

out:
	mutex_unlock(&info->mutex);
	return ret;
}

static ssize_t pn547_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
	struct sec_nfc_info *info = container_of(file->private_data, struct sec_nfc_info, miscdev);
	int ret;

	count = min_t(size_t, count, PN547_MAX_BUFFER_SIZE);
	mutex_lock(&info->mutex);
	if (info->removed || info->mode == SEC_NFC_MODE_OFF) {
		ret = -ENODEV;
		goto out;
	}

	if (copy_from_user(info->buf, buf, count)) {
		ret = -EFAULT;
		goto out;
	}

	ret = i2c_master_send(info->client, info->buf, count);
	if (ret != count) {
		/* The stock controller retries once if it was in standby. */
		fsleep(10000);
		ret = i2c_master_send(info->client, info->buf, count);
	}
	if (ret != count)
		ret = -EIO;

out:
	mutex_unlock(&info->mutex);
	return ret;
}

static int pn547_set_power(struct sec_nfc_info *info, unsigned long cmd)
{
	switch (cmd) {
	case PN547_POWER_OFF:
		pn547_end_read(info, -ENODEV);
		sec_nfc_set_irq_wake(info, false);
		gpiod_set_value_cansleep(info->firm, 0);
		gpiod_set_value_cansleep(info->ven, 0);
		fsleep(5000);
		info->mode = SEC_NFC_MODE_OFF;
		break;
	case PN547_POWER_ON:
		gpiod_set_value_cansleep(info->firm, 0);
		gpiod_set_value_cansleep(info->ven, 1);
		fsleep(5000);
		info->mode = SEC_NFC_MODE_FIRMWARE;
		sec_nfc_set_irq_wake(info, true);
		break;
	case PN547_POWER_FW_DOWNLOAD:
		pn547_end_read(info, -EL3RST);
		gpiod_set_value_cansleep(info->ven, 1);
		gpiod_set_value_cansleep(info->firm, 1);
		fsleep(5000);
		gpiod_set_value_cansleep(info->ven, 0);
		fsleep(5000);
		gpiod_set_value_cansleep(info->ven, 1);
		fsleep(5000);
		info->mode = SEC_NFC_MODE_BOOTLOADER;
		sec_nfc_set_irq_wake(info, true);
		break;
	case PN547_CANCEL_READ:
		pn547_end_read(info, -ECANCELED);
		break;
	case PN547_FIRMWARE_HIGH:
		gpiod_set_value_cansleep(info->firm, 1);
		fsleep(10000);
		break;
	case PN547_POWER_RESET:
		pn547_end_read(info, -EL3RST);
		fsleep(10000);
		gpiod_set_value_cansleep(info->ven, 0);
		fsleep(15000);
		gpiod_set_value_cansleep(info->ven, 1);
		fsleep(10000);
		if (!info->mode)
			info->mode = SEC_NFC_MODE_FIRMWARE;
		sec_nfc_set_irq_wake(info, true);
		break;
	case PN547_FIRMWARE_LOW:
		gpiod_set_value_cansleep(info->firm, 0);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static long pn547_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct sec_nfc_info *info = container_of(file->private_data, struct sec_nfc_info, miscdev);
	int ret;

	mutex_lock(&info->mutex);
	if (info->removed)
		ret = -ENODEV;
	else if (cmd == PN547_SET_PWR)
		ret = pn547_set_power(info, arg);
	else if (cmd == PN547_GET_IRQ_STATE)
		ret = gpiod_get_value_cansleep(info->irq_gpio);
	else
		ret = -EINVAL;
	mutex_unlock(&info->mutex);

	return ret;
}

static int pn547_flush(struct file *file, fl_owner_t id)
{
	struct sec_nfc_info *info = container_of(file->private_data, struct sec_nfc_info, miscdev);

	mutex_lock(&info->mutex);
	if (!info->removed)
		pn547_end_read(info, 0);
	mutex_unlock(&info->mutex);

	return 0;
}

static int pn547_release(struct inode *inode, struct file *file)
{
	struct sec_nfc_info *info = container_of(file->private_data, struct sec_nfc_info, miscdev);

	mutex_lock(&info->mutex);
	info->open = false;
	if (!info->removed) {
		pn547_end_read(info, 0);
		gpiod_set_value_cansleep(info->firm, 0);
		sec_nfc_set_irq_wake(info, false);
	}
	mutex_unlock(&info->mutex);
	sec_nfc_put(info);

	return 0;
}

static const struct file_operations pn547_fops = {
	.owner = THIS_MODULE,
	.read = pn547_read,
	.write = pn547_write,
	.open = sec_nfc_open,
	.flush = pn547_flush,
	.release = pn547_release,
	.unlocked_ioctl = pn547_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = pn547_ioctl,
#endif
	.llseek = noop_llseek,
};

static const struct file_operations sec_nfc_fops = {
	.owner = THIS_MODULE,
	.read = sec_nfc_read,
	.write = sec_nfc_write,
	.poll = sec_nfc_poll,
	.open = sec_nfc_open,
	.release = sec_nfc_release,
	.unlocked_ioctl = sec_nfc_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = sec_nfc_ioctl,
#endif
	.llseek = noop_llseek,
};

static void sec_nfc_unregister_wake(void *data)
{
	wakeup_source_unregister(data);
}

static void sec_nfc_disable_clk_wake(void *data)
{
	disable_irq_wake((unsigned long)data);
}

static ssize_t nfc_support_show(const struct class *class,
				const struct class_attribute *attribute, char *buf)
{
	return 0;
}
static CLASS_ATTR_RO(nfc_support);

static void sec_nfc_destroy_class(void *data)
{
	class_destroy(data);
}

static int sec_nfc_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct sec_nfc_info *info;
	struct class *nfc_class;
	int clk_irq, ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;

	info = kzalloc_obj(*info);
	if (!info)
		return -ENOMEM;

	kref_init(&info->ref);
	info->client = client;
	info->pn547 = of_device_get_match_data(dev) == &pn547_fops;
	mutex_init(&info->mutex);
	init_waitqueue_head(&info->read_wait);
	ret = devm_add_action_or_reset(dev, sec_nfc_put, info);
	if (ret)
		return ret;

	info->ven = devm_gpiod_get(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(info->ven))
		return dev_err_probe(dev, PTR_ERR(info->ven), "enable GPIO unavailable\n");

	info->firm = devm_gpiod_get(dev, "firmware", GPIOD_OUT_LOW);
	if (IS_ERR(info->firm))
		return dev_err_probe(dev, PTR_ERR(info->firm), "firmware GPIO unavailable\n");

	info->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(info->irq_gpio))
		return dev_err_probe(dev, PTR_ERR(info->irq_gpio), "IRQ GPIO unavailable\n");

	info->clk_req = devm_gpiod_get_optional(dev, "clock-request", GPIOD_IN);
	if (IS_ERR(info->clk_req))
		return dev_err_probe(dev, PTR_ERR(info->clk_req), "clock request GPIO unavailable\n");

	info->clk = devm_clk_get_optional(dev, NULL);
	if (IS_ERR(info->clk))
		return dev_err_probe(dev, PTR_ERR(info->clk), "NFC clock unavailable\n");

	ret = devm_regulator_get_enable(dev, "pvdd");
	if (ret)
		return dev_err_probe(dev, ret, "PVDD unavailable\n");
	fsleep(1000);

	ret = devm_device_init_wakeup(dev);
	if (ret)
		return ret;

	info->host_wake = wakeup_source_register(dev, SEC_NFC_DRIVER_NAME);
	if (!info->host_wake)
		return -ENOMEM;

	ret = devm_add_action_or_reset(dev, sec_nfc_unregister_wake, info->host_wake);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, client->irq, NULL,
					info->pn547 ? pn547_irq_thread : sec_nfc_irq_thread,
					IRQF_ONESHOT | (info->pn547 ? IRQF_NO_AUTOEN : 0),
					info->pn547 ? PN547_DRIVER_NAME : SEC_NFC_DRIVER_NAME,
					info);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request data IRQ\n");

	if (info->clk_req) {
		clk_irq = gpiod_to_irq(info->clk_req);
		if (clk_irq < 0)
			return dev_err_probe(dev, clk_irq, "failed to map clock IRQ\n");

		ret = devm_request_threaded_irq(dev, clk_irq, NULL, sec_nfc_clk_irq_thread,
						IRQF_TRIGGER_RISING | IRQF_ONESHOT |
						(info->clk ? IRQF_TRIGGER_FALLING : 0),
						"sec-nfc-clk", info);
		if (ret)
			return dev_err_probe(dev, ret, "failed to request clock IRQ\n");

		if (!enable_irq_wake(clk_irq)) {
			ret = devm_add_action_or_reset(dev, sec_nfc_disable_clk_wake,
						       (void *)(unsigned long)clk_irq);
			if (ret)
				return ret;
		}
	}

	i2c_set_clientdata(client, info);
	info->miscdev = (struct miscdevice) {
		.minor = MISC_DYNAMIC_MINOR,
		.name = info->pn547 ? PN547_DRIVER_NAME : SEC_NFC_DRIVER_NAME,
		.fops = info->pn547 ? &pn547_fops : &sec_nfc_fops,
		.parent = dev,
	};

	nfc_class = class_create("nfc_sec");
	if (IS_ERR(nfc_class))
		return dev_err_probe(dev, PTR_ERR(nfc_class), "failed to register NFC class\n");

	ret = devm_add_action_or_reset(dev, sec_nfc_destroy_class, nfc_class);
	if (ret)
		return ret;

	ret = class_create_file(nfc_class, &class_attr_nfc_support);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register NFC support attribute\n");

	return misc_register(&info->miscdev);
}

static void sec_nfc_remove(struct i2c_client *client)
{
	struct sec_nfc_info *info = i2c_get_clientdata(client);

	misc_deregister(&info->miscdev);
	mutex_lock(&info->mutex);
	if (info->pn547)
		pn547_set_power(info, PN547_POWER_OFF);
	else
		sec_nfc_set_mode(info, SEC_NFC_MODE_OFF);
	info->removed = true;
	wake_up_interruptible(&info->read_wait);
	mutex_unlock(&info->mutex);
}

static int sec_nfc_suspend(struct device *dev)
{
	struct sec_nfc_info *info = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&info->mutex);
	ret = info->mode == SEC_NFC_MODE_BOOTLOADER ? -EBUSY : 0;
	mutex_unlock(&info->mutex);

	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(sec_nfc_pm_ops, sec_nfc_suspend, NULL);

static const struct of_device_id sec_nfc_of_match[] = {
	{ .compatible = "samsung,sec-nfc" },
	{ .compatible = "nxp,pn547-android", .data = &pn547_fops },
	{ }
};
MODULE_DEVICE_TABLE(of, sec_nfc_of_match);

static struct i2c_driver sec_nfc_driver = {
	.driver = {
		.name = SEC_NFC_DRIVER_NAME,
		.of_match_table = sec_nfc_of_match,
		.pm = pm_sleep_ptr(&sec_nfc_pm_ops),
	},
	.probe = sec_nfc_probe,
	.remove = sec_nfc_remove,
};
module_i2c_driver(sec_nfc_driver);

MODULE_DESCRIPTION("Samsung NFC N2 Android transport");
MODULE_LICENSE("GPL");
