// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2015-2019 Samsung Electronics Co., Ltd. */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/gpio/consumer.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "mstdrv.h"

#define MST_POWER_TIMEOUT	(90 * HZ)
#define MST_POWER_SETTLE_MS	40
#define MST_QSEE_TEST_COMMAND	0x000a0000

struct samsung_mst {
	struct device *sysfs_dev;
	struct gpio_desc *power;
	struct gpio_desc *enable;
	struct gpio_desc *data;
	struct qcom_tzmem_pool *tz_pool;
	struct delayed_work power_work;
	struct mutex lock;
	unsigned long power_deadline;
};

struct mst_qsee_request {
	__le32 command;
	__le32 data;
};

struct mst_qsee_response {
	__le32 data;
	__le32 status;
};

static struct class mst_class = {
	.name = "mstldo",
};

static void mst_power_off(struct samsung_mst *mst)
{
	mst->power_deadline = 0;
	gpiod_set_value_cansleep(mst->power, 0);
}

static void mst_power_timeout(struct work_struct *work)
{
	struct samsung_mst *mst = container_of(to_delayed_work(work),
					      struct samsung_mst, power_work);
	unsigned long now;

	guard(mutex)(&mst->lock);
	now = jiffies;
	if (mst->power_deadline && time_before(now, mst->power_deadline)) {
		mod_delayed_work(system_wq, &mst->power_work,
				 mst->power_deadline - now);
		return;
	}
	mst_power_off(mst);
}

static void mst_power_on(struct samsung_mst *mst)
{
	gpiod_set_value_cansleep(mst->power, 1);
	mst->power_deadline = jiffies + MST_POWER_TIMEOUT;
	mod_delayed_work(system_wq, &mst->power_work, MST_POWER_TIMEOUT);
	msleep(MST_POWER_SETTLE_MS);
}

static int mst_qsee_transmit(struct samsung_mst *mst, unsigned int track)
{
	struct mst_qsee_request *req __free(qcom_tzmem) = NULL;
	struct mst_qsee_response *rsp __free(qcom_tzmem) = NULL;
	u32 app_id;
	int ret;

	ret = qcom_scm_qseecom_app_get_id("mst", &app_id);
	if (ret)
		return ret;

	req = qcom_tzmem_alloc(mst->tz_pool, sizeof(*req), GFP_KERNEL);
	rsp = qcom_tzmem_alloc(mst->tz_pool, sizeof(*rsp), GFP_KERNEL);
	if (!req || !rsp)
		return -ENOMEM;

	*req = (struct mst_qsee_request) {
		.command = cpu_to_le32(MST_QSEE_TEST_COMMAND | (track - 1)),
	};
	*rsp = (struct mst_qsee_response) {};
	ret = qcom_scm_qseecom_app_send(app_id, req, sizeof(*req), rsp, sizeof(*rsp));
	if (ret)
		return ret;

	return rsp->status ? -EIO : 0;
}

static ssize_t support_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	return sysfs_emit(buf, "1\n");
}
static DEVICE_ATTR_RO(support);

static ssize_t transmit_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	return sysfs_emit(buf, "waiting\n");
}

static ssize_t transmit_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct samsung_mst *mst = dev_get_drvdata(dev);
	unsigned int cmd;
	int ret;

	ret = kstrtouint(buf, 10, &cmd);
	if (ret)
		return ret;

	guard(mutex)(&mst->lock);
	switch (cmd) {
	case 0:
		mst_power_off(mst);
		return count;
	case 1:
		mst_power_on(mst);
		return count;
	case 2:
	case 3:
		mst_power_on(mst);
		if (mst->enable)
			samsung_mst_transmit_gpio(mst->enable, mst->data, cmd - 1);
		else
			ret = mst_qsee_transmit(mst, cmd - 1);
		mst_power_off(mst);
		if (ret)
			return ret;
		return count;
	default:
		return -EINVAL;
	}
}
static DEVICE_ATTR(transmit, 0660, transmit_show, transmit_store);

static struct attribute *mst_attrs[] = {
	&dev_attr_support.attr,
	&dev_attr_transmit.attr,
	NULL,
};
ATTRIBUTE_GROUPS(mst);

static int samsung_mst_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct samsung_mst *mst;

	mst = devm_kzalloc(dev, sizeof(*mst), GFP_KERNEL);
	if (!mst)
		return -ENOMEM;

	mst->power = devm_gpiod_get(dev, "power", GPIOD_OUT_LOW);
	if (IS_ERR(mst->power))
		return dev_err_probe(dev, PTR_ERR(mst->power), "MST power GPIO unavailable\n");

	if (of_device_is_compatible(dev->of_node, "samsung,a52sxq-mst-gpio")) {
		mst->enable = devm_gpiod_get(dev, "enable", GPIOD_OUT_LOW);
		if (IS_ERR(mst->enable))
			return dev_err_probe(dev, PTR_ERR(mst->enable), "MST enable GPIO unavailable\n");

		mst->data = devm_gpiod_get(dev, "data", GPIOD_OUT_LOW);
		if (IS_ERR(mst->data))
			return dev_err_probe(dev, PTR_ERR(mst->data), "MST data GPIO unavailable\n");

		if (gpiod_cansleep(mst->data))
			return dev_err_probe(dev, -EINVAL, "MST needs a non-sleeping data GPIO\n");
	} else {
		const struct qcom_tzmem_pool_config pool = {
			.initial_size = PAGE_SIZE,
			.policy = QCOM_TZMEM_POLICY_STATIC,
		};

		if (!IS_ENABLED(CONFIG_QCOM_QSEECOM))
			return dev_err_probe(dev, -ENODEV, "MST requires QSEECOM\n");

		if (!qcom_scm_is_available())
			return -EPROBE_DEFER;

		mst->tz_pool = devm_qcom_tzmem_pool_new(dev, &pool);
		if (IS_ERR(mst->tz_pool))
			return dev_err_probe(dev, PTR_ERR(mst->tz_pool), "MST TZ memory unavailable\n");
	}

	mutex_init(&mst->lock);
	INIT_DELAYED_WORK(&mst->power_work, mst_power_timeout);
	platform_set_drvdata(pdev, mst);

	mst->sysfs_dev = device_create_with_groups(&mst_class, dev, 0, mst,
						   mst_groups, "mst_drv");
	return PTR_ERR_OR_ZERO(mst->sysfs_dev);
}

static int samsung_mst_suspend(struct device *dev)
{
	struct samsung_mst *mst = dev_get_drvdata(dev);

	cancel_delayed_work_sync(&mst->power_work);
	guard(mutex)(&mst->lock);
	mst_power_off(mst);
	return 0;
}

static void samsung_mst_remove(struct platform_device *pdev)
{
	struct samsung_mst *mst = platform_get_drvdata(pdev);

	device_unregister(mst->sysfs_dev);
	samsung_mst_suspend(&pdev->dev);
}

static DEFINE_SIMPLE_DEV_PM_OPS(mst_pm_ops, samsung_mst_suspend, NULL);

static const struct of_device_id samsung_mst_of_match[] = {
	{ .compatible = "samsung,a52sxq-mst-gpio" },
	{ .compatible = "samsung,a52sxq-mst-qsee" },
	{}
};
MODULE_DEVICE_TABLE(of, samsung_mst_of_match);

static struct platform_driver samsung_mst_driver = {
	.probe = samsung_mst_probe,
	.remove = samsung_mst_remove,
	.driver = {
		.name = "samsung-mst",
		.of_match_table = samsung_mst_of_match,
		.pm = pm_sleep_ptr(&mst_pm_ops),
	},
};

static int __init samsung_mst_init(void)
{
	int ret;

	ret = class_register(&mst_class);
	if (ret)
		return ret;

	ret = platform_driver_register(&samsung_mst_driver);
	if (ret)
		class_unregister(&mst_class);
	return ret;
}
device_initcall(samsung_mst_init);

MODULE_DESCRIPTION("Samsung Galaxy A52s MST controller");
MODULE_LICENSE("GPL");
