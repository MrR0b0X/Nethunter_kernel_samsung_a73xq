// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ABOV A96T356 grip sensors on Samsung Galaxy M52.
 * Register, event and sysfs interfaces based on the Samsung OSRC
 * a96t3x6 and a96t3x6_sub drivers.
 * Copyright (C) 2017 Samsung Electronics Co.Ltd
 * Original author: YunJae Hwang <yjz.hwang@samsung.com>
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_wakeup.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>

#define A96T356_FW_VERSION		0x01
#define A96T356_BUTTON_STATUS		0x07
#define A96T356_GRIP_STATUS		GENMASK(5, 4)
#define A96T356_MODEL			0x14
#define A96T356_SAR_MODE		0x17
#define A96T356_SW_RESET		0x1a
#define A96T356_ALWAYS_ACTIVE		0x20
#define A96T356_SAR_ENABLE		0x24
#define A96T356_SAR_NOISE_THRESHOLD	0x26
#define A96T356_SAR_BASELINE		0x28
#define A96T356_SAR_DIFFDATA		0x2a
#define A96T356_SAR_RAWDATA		0x2e
#define A96T356_SAR_THRESHOLD		0x32

#define A96T356_CMD_ON			0x20
#define A96T356_CMD_OFF			0x10
#define A96T356_ACTIVE_READY		0x21
#define A96T356_NEAR			1
#define A96T356_FAR			2
#define A96T356_UNKNOWN			1
#define A96T356_NORMAL			2
#define A96T356_NOTIFY_BOOT		3
#define A96T356_NOTIFY_FORCE		4

#define A96T356_MAIN_ADDR		0x20
#define A96T356_SUB_ADDR		0x21
#define A96T356_MAIN_MODEL		0xa2
#define A96T356_SUB_MODEL		0xa3
#define A96T356_FW_BLOCK_SIZE		32
#define A96T356_FW_START		0x0800
#define A96T356_FW_END			0x4000
#define A96T356_FW_MODEL_OFFSET		1
#define A96T356_FW_VERSION_OFFSET	5
#define A96T356_FW_CHECKSUM_OFFSET	8

enum a96t356_fw_state {
	A96T356_FW_PASS,
	A96T356_FW_DOWNLOADING,
	A96T356_FW_FAIL,
};

struct a96t356 {
	struct i2c_client *client;
	struct input_dev *input;
	struct input_dev *notifier;
	struct regulator *supply;
	struct list_head node;
	struct mutex lock;
	const char *name;
	enum a96t356_fw_state fw_state;
	bool powered;
	bool suspended;
	bool enabled;
	bool near;
	bool earjack;
	bool skip_events;
	bool notify;
	bool unknown;
	bool motion;
	bool seen_grip;
	bool wake_irq;
	bool removing;
};

static struct class *a96t356_sensors;
static struct class *a96t356_events;
static struct device *a96t356_links;
static LIST_HEAD(a96t356_devices);
static DEFINE_MUTEX(a96t356_devices_lock);

static u8 a96t356_model_expected(const struct a96t356 *data)
{
	return data->client->addr == A96T356_SUB_ADDR ? A96T356_SUB_MODEL : A96T356_MAIN_MODEL;
}

static int a96t356_power(struct a96t356 *data, bool on)
{
	int ret;

	if (data->powered == on)
		return 0;

	ret = on ? regulator_enable(data->supply) : regulator_disable(data->supply);
	if (!ret)
		data->powered = on;
	return ret;
}

static void a96t356_power_off(void *arg)
{
	struct a96t356 *data = arg;
	int ret;

	ret = a96t356_power(data, false);
	if (ret)
		dev_err(&data->client->dev, "failed to disable the grip supply: %d\n", ret);
}

static int a96t356_read(struct a96t356 *data, u8 reg, void *buf, size_t len)
{
	int ret, attempt;

	/* The stock devices use separate I2C transfers for the address and data. */
	for (attempt = 0; attempt < 3; attempt++) {
		ret = i2c_master_send(data->client, &reg, 1);
		if (ret == 1) {
			ret = i2c_master_recv(data->client, buf, len);
			if (ret == len)
				return 0;
		}
		if (attempt < 2)
			usleep_range(10000, 11000);
	}
	return ret < 0 ? ret : -EIO;
}

static int a96t356_command(struct a96t356 *data, u8 reg, bool on)
{
	u8 cmd[] = { reg, on ? A96T356_CMD_ON : A96T356_CMD_OFF };
	int ret, attempt;

	for (attempt = 0; attempt < 3; attempt++) {
		ret = i2c_master_send(data->client, cmd, sizeof(cmd));
		if (ret == sizeof(cmd))
			return 0;
		if (attempt < 2)
			usleep_range(10000, 11000);
	}
	return ret < 0 ? ret : -EIO;
}

static int a96t356_read_version(struct a96t356 *data, u8 *model, u8 *version)
{
	int attempt, ret, sleep_ret;
	u8 active;

	for (attempt = 0; attempt < 3; attempt++) {
		ret = a96t356_command(data, A96T356_ALWAYS_ACTIVE, true);
		if (ret)
			continue;
		msleep(20);
		ret = a96t356_read(data, A96T356_ALWAYS_ACTIVE, &active, sizeof(active));
		if (!ret) {
			if (active == A96T356_ACTIVE_READY)
				break;
			ret = -ETIMEDOUT;
		}
	}

	if (!ret)
		ret = a96t356_read(data, A96T356_FW_VERSION, version, sizeof(*version));
	if (!ret)
		ret = a96t356_read(data, A96T356_MODEL, model, sizeof(*model));
	sleep_ret = a96t356_command(data, A96T356_ALWAYS_ACTIVE, false);
	return ret ?: sleep_ret;
}

static void a96t356_report(struct a96t356 *data, bool near)
{
	data->near = near;
	input_report_rel(data->input, REL_MISC, near ? A96T356_NEAR : A96T356_FAR);
	input_report_rel(data->input, REL_X,
			 data->unknown ? A96T356_UNKNOWN : A96T356_NORMAL);
	input_sync(data->input);
}

static void a96t356_report_initial(struct a96t356 *data)
{
	u8 diff[2], threshold[2];

	if (!data->skip_events &&
	    !a96t356_read(data, A96T356_SAR_THRESHOLD, threshold, sizeof(threshold)) &&
	    !a96t356_read(data, A96T356_SAR_DIFFDATA, diff, sizeof(diff)))
		a96t356_report(data, get_unaligned_be16(diff) > get_unaligned_be16(threshold));
}

static irqreturn_t a96t356_irq(int irq, void *arg)
{
	struct a96t356 *data = arg;
	u8 value, status;
	bool near;
	int ret;

	mutex_lock(&data->lock);
	ret = a96t356_read(data, A96T356_BUTTON_STATUS, &value, 1);
	if (ret) {
		dev_err_ratelimited(&data->client->dev, "failed to read grip state: %d\n", ret);
		goto unlock;
	}

	status = FIELD_GET(A96T356_GRIP_STATUS, value);
	if (!status || !data->enabled || data->skip_events)
		goto unlock;

	near = !(status & 1);
	if (data->unknown && data->motion) {
		if (near)
			data->seen_grip = true;
		else if (data->seen_grip)
			data->unknown = false;
	}
	a96t356_report(data, near);
unlock:
	mutex_unlock(&data->lock);
	return IRQ_HANDLED;
}

static ssize_t enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(data->enabled));
}

static ssize_t grip_sar_enable_show(struct device *dev, struct device_attribute *attr,
				    char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", !READ_ONCE(data->skip_events));
}

static ssize_t grip_sar_enable_store(struct device *dev, struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	unsigned int command;
	int ret;

	ret = kstrtouint(buf, 10, &command);
	if (ret)
		return ret;

	guard(mutex)(&data->lock);
	if (data->removing)
		return -ENODEV;
	switch (command) {
	case 0:
	case 1:
		if (data->enabled == !!command)
			break;

		ret = a96t356_command(data, A96T356_SAR_ENABLE, command);
		if (ret)
			return ret;

		data->enabled = command;
		if (command) {
			a96t356_report_initial(data);
			enable_irq(data->client->irq);
		} else {
			disable_irq_nosync(data->client->irq);
		}
		break;
	case 2:
		data->skip_events = true;
		data->motion = true;
		data->unknown = false;
		data->seen_grip = false;
		a96t356_report(data, false);
		break;
	case 3:
		data->skip_events = false;
		break;
	default:
		return -EINVAL;
	}

	return count;
}
static DEVICE_ATTR(enable, 0664, enable_show, grip_sar_enable_store);
static DEVICE_ATTR(grip_sar_enable, 0664, grip_sar_enable_show, grip_sar_enable_store);

static void a96t356_unknown(struct a96t356 *data, int reason)
{
	if (!data->notify || data->skip_events)
		return;

	data->motion = false;
	data->seen_grip = false;
	if (!data->unknown) {
		data->unknown = true;
		input_report_rel(data->input, REL_X, A96T356_UNKNOWN);
		input_sync(data->input);
	}

	input_report_rel(data->notifier, REL_X, reason);
	input_sync(data->notifier);
}

static ssize_t motion_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", READ_ONCE(data->motion) ?
			  "motion_detect" : "motion_non_detect");
}

static ssize_t motion_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	bool motion;
	int ret;

	ret = kstrtobool(buf, &motion);
	if (ret)
		return ret;

	guard(mutex)(&data->lock);
	data->motion = motion;
	return count;
}
static DEVICE_ATTR(motion, 0664, motion_show, motion_store);

static ssize_t unknown_state_show(struct device *dev, struct device_attribute *attr,
				   char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", READ_ONCE(data->unknown) ? "UNKNOWN" : "NORMAL");
}

static ssize_t unknown_state_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	bool unknown;
	int ret;

	ret = kstrtobool(buf, &unknown);
	if (ret)
		return ret;

	guard(mutex)(&data->lock);
	if (unknown)
		a96t356_unknown(data, A96T356_NOTIFY_FORCE);
	else
		data->unknown = false;
	return count;
}
static DEVICE_ATTR(unknown_state, 0664, unknown_state_show, unknown_state_store);

static ssize_t noti_enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(data->notify));
}

static ssize_t noti_enable_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	bool notify;
	int ret;

	ret = kstrtobool(buf, &notify);
	if (ret)
		return ret;

	guard(mutex)(&data->lock);
	data->notify = notify;
	if (notify)
		a96t356_unknown(data, A96T356_NOTIFY_BOOT);
	return count;
}
static DEVICE_ATTR(noti_enable, 0664, noti_enable_show, noti_enable_store);

static ssize_t vendor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "ABOV\n");
}
static DEVICE_ATTR_RO(vendor);

static ssize_t name_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", data->client->addr == A96T356_SUB_ADDR ?
			  "A96T3X6_SUB" : "A96T3X6");
}
static DEVICE_ATTR_RO(name);

static int a96t356_request_fw(struct a96t356 *data, const struct firmware **fw)
{
	struct device *dev = &data->client->dev;
	const char *name;
	int ret;

	ret = device_property_read_string(dev, "firmware-name", &name);
	if (ret)
		return ret;
	return request_firmware_direct(fw, name, dev);
}

static int a96t356_check_fw(struct a96t356 *data, const struct firmware *fw)
{
	u16 checksum = 0;
	size_t i;

	if (fw->size != A96T356_FW_BLOCK_SIZE + A96T356_FW_END - A96T356_FW_START ||
	    fw->data[A96T356_FW_MODEL_OFFSET] != a96t356_model_expected(data) ||
	    !fw->data[A96T356_FW_VERSION_OFFSET])
		return -EINVAL;

	for (i = A96T356_FW_BLOCK_SIZE; i < fw->size; i++)
		checksum += fw->data[i];
	return checksum == get_unaligned_be16(fw->data + A96T356_FW_CHECKSUM_OFFSET) ?
		0 : -EBADMSG;
}

static int a96t356_fw_send(struct i2c_client *client, const u8 *buf, size_t len)
{
	int ret = i2c_master_send(client, buf, len);

	if (ret < 0)
		return ret;
	return ret == len ? 0 : -EIO;
}

static int a96t356_fw_recv(struct i2c_client *client, u8 *buf, size_t len)
{
	int ret = i2c_master_recv(client, buf, len);

	if (ret < 0)
		return ret;
	return ret == len ? 0 : -EIO;
}

static int a96t356_fw_enter(struct i2c_client *client)
{
	const u8 enter[] = { 0xac, 0x5b };
	u8 reply;
	int ret;

	ret = a96t356_fw_send(client, enter, sizeof(enter));
	if (ret)
		return ret;
	ret = a96t356_fw_recv(client, &reply, sizeof(reply));
	if (ret)
		return ret;
	return reply == 0x3b ? 0 : -ENODEV;
}

static int a96t356_fw_checksum(struct i2c_client *client, const struct firmware *fw)
{
	const u8 read_checksum[] = { 0xac, 0x9e, 0x00, 0x00, 0x3f, 0xff };
	const u8 readback = 0;
	u8 reply[6];
	int ret;

	ret = a96t356_fw_send(client, read_checksum, sizeof(read_checksum));
	if (ret)
		return ret;
	usleep_range(5000, 6000);

	ret = a96t356_fw_send(client, &readback, sizeof(readback));
	if (ret)
		return ret;
	usleep_range(5000, 6000);

	ret = a96t356_fw_recv(client, reply, sizeof(reply));
	if (ret)
		return ret;
	return get_unaligned_be16(reply + 4) ==
	       get_unaligned_be16(fw->data + A96T356_FW_CHECKSUM_OFFSET) ? 0 : -EBADMSG;
}

static int a96t356_fw_program(struct i2c_client *client, const struct firmware *fw)
{
	const u8 erase[] = { 0xac, 0x2d };
	u8 block[4 + A96T356_FW_BLOCK_SIZE] = { 0xac, 0x7a };
	unsigned int addr, offset;
	int ret, status;
	u8 busy;

	ret = a96t356_fw_send(client, erase, sizeof(erase));
	if (ret)
		return ret;
	msleep(1400);

	for (addr = A96T356_FW_START, offset = A96T356_FW_BLOCK_SIZE;
	     offset < fw->size; addr += A96T356_FW_BLOCK_SIZE, offset += A96T356_FW_BLOCK_SIZE) {
		put_unaligned_be16(addr, block + 2);
		memcpy(block + 4, fw->data + offset, A96T356_FW_BLOCK_SIZE);
		ret = a96t356_fw_send(client, block, sizeof(block));
		if (ret)
			return ret;
		usleep_range(3000, 3500);
		ret = read_poll_timeout(a96t356_fw_recv, status, status || !busy,
					1000, 500000, false, client, &busy, sizeof(busy));
		if (ret || status)
			return ret ?: status;
	}

	return a96t356_fw_checksum(client, fw);
}

static struct a96t356 *a96t356_peer(struct a96t356 *data)
{
	struct a96t356 *peer;

	lockdep_assert_held(&a96t356_devices_lock);
	list_for_each_entry(peer, &a96t356_devices, node) {
		if (peer != data && peer->client->adapter == data->client->adapter &&
		    regulator_is_equal(peer->supply, data->supply))
			return peer;
	}
	return NULL;
}

static int a96t356_power_cycle(struct a96t356 *data, struct a96t356 *peer)
{
	int ret, data_ret, peer_ret;

	ret = a96t356_power(data, false);
	if (ret)
		return ret;
	ret = a96t356_power(peer, false);
	if (ret)
		goto restore;

	ret = regulator_is_enabled(data->supply);
	if (ret > 0)
		ret = -EBUSY;
	if (!ret)
		msleep(50);

restore:
	data_ret = a96t356_power(data, true);
	peer_ret = a96t356_power(peer, true);
	if (ret)
		return ret;
	return data_ret ?: peer_ret;
}

static int a96t356_restore_grip(struct a96t356 *data)
{
	int ret;

	if (!data->powered) {
		ret = a96t356_power(data, true);
		if (ret)
			goto fail;
		msleep(150);
	}

	ret = a96t356_command(data, A96T356_SAR_MODE, data->earjack);
	if (!ret) {
		msleep(40);
		ret = a96t356_command(data, A96T356_SAR_ENABLE, data->enabled);
	}
	if (ret)
		goto fail;

	if (data->enabled) {
		a96t356_report_initial(data);
		enable_irq(data->client->irq);
	}
	return 0;

fail:
	data->enabled = false;
	dev_err(&data->client->dev, "failed to restore grip sensing: %d\n", ret);
	return ret;
}

static int a96t356_flash(struct a96t356 *data, struct a96t356 *peer,
			 const struct firmware *fw)
{
	const u8 exit[] = { 0xac, 0xe1 };
	int attempt, ret, exit_ret, restore_ret, peer_ret;
	u8 model, version;

	if (data->enabled)
		disable_irq_nosync(data->client->irq);
	if (peer->enabled)
		disable_irq_nosync(peer->client->irq);

	for (attempt = 0; attempt < 5; attempt++) {
		ret = a96t356_power_cycle(data, peer);
		if (ret)
			goto settle;

		usleep_range(45000, 46000);
		ret = a96t356_fw_enter(data->client);
		if (!ret)
			break;
	}

	if (!ret) {
		ret = a96t356_fw_program(data->client, fw);
		exit_ret = a96t356_fw_send(data->client, exit, sizeof(exit));
		if (!ret)
			ret = exit_ret;
	}

	restore_ret = a96t356_power_cycle(data, peer);
	if (!ret)
		ret = restore_ret;

settle:
	msleep(150);

	if (!ret) {
		ret = a96t356_read_version(data, &model, &version);
		if (!ret && (model != fw->data[A96T356_FW_MODEL_OFFSET] ||
			     version != fw->data[A96T356_FW_VERSION_OFFSET]))
			ret = -EBADMSG;
	}

	restore_ret = a96t356_restore_grip(data);
	peer_ret = a96t356_restore_grip(peer);
	if (ret)
		return ret;
	return restore_ret ?: peer_ret;
}

static ssize_t grip_firm_update_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	const struct firmware *fw __free(firmware) = NULL;
	struct a96t356 *peer;
	int ret;

	if (!sysfs_streq(buf, "s") && !sysfs_streq(buf, "S"))
		return -EINVAL;

	guard(mutex)(&a96t356_devices_lock);
	peer = a96t356_peer(data);
	if (!peer || list_empty(&data->node))
		return -ENODEV;

	guard(mutex)(&data->lock);
	mutex_lock_nested(&peer->lock, SINGLE_DEPTH_NESTING);
	if (data->removing || peer->removing || data->suspended || peer->suspended) {
		ret = -EBUSY;
		goto unlock_peer;
	}

	WRITE_ONCE(data->fw_state, A96T356_FW_DOWNLOADING);
	ret = a96t356_request_fw(data, &fw);
	if (!ret)
		ret = a96t356_check_fw(data, fw);
	if (!ret)
		ret = a96t356_flash(data, peer, fw);
	WRITE_ONCE(data->fw_state, ret ? A96T356_FW_FAIL : A96T356_FW_PASS);

unlock_peer:
	mutex_unlock(&peer->lock);
	return ret ?: count;
}
static DEVICE_ATTR(grip_firm_update, 0220, NULL, grip_firm_update_store);

static ssize_t grip_firm_update_status_show(struct device *dev,
					    struct device_attribute *attr,
					    char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);

	switch (READ_ONCE(data->fw_state)) {
	case A96T356_FW_DOWNLOADING:
		return sysfs_emit(buf, "Downloading\n");
	case A96T356_FW_FAIL:
		return sysfs_emit(buf, "Fail\n");
	default:
		return sysfs_emit(buf, "PASS\n");
	}
}
static DEVICE_ATTR_RO(grip_firm_update_status);

static ssize_t grip_firm_version_phone_show(struct device *dev,
					    struct device_attribute *attr,
					    char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	const struct firmware *fw __free(firmware) = NULL;
	int ret;

	ret = a96t356_request_fw(data, &fw);
	if (ret)
		return ret;
	if (fw->size < A96T356_FW_BLOCK_SIZE)
		return -EINVAL;
	return sysfs_emit(buf, "0x%02x%02x\n",
			  fw->data[A96T356_FW_MODEL_OFFSET], fw->data[A96T356_FW_VERSION_OFFSET]);
}
static DEVICE_ATTR_RO(grip_firm_version_phone);

static ssize_t grip_firm_version_panel_show(struct device *dev, struct device_attribute *attr,
				       char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	u8 model, version;
	int ret;

	guard(mutex)(&data->lock);
	ret = a96t356_read_version(data, &model, &version);
	if (ret)
		return ret;

	return sysfs_emit(buf, "0x%02x%02x\n", model, version);
}
static DEVICE_ATTR_RO(grip_firm_version_panel);

static ssize_t grip_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	u8 diff[4];
	int ret;

	guard(mutex)(&data->lock);
	ret = a96t356_read(data, A96T356_SAR_DIFFDATA, diff, sizeof(diff));
	if (ret)
		return ret;
	return sysfs_emit(buf, "%u,%u\n", get_unaligned_be16(diff),
			  get_unaligned_be16(diff + 2));
}
static DEVICE_ATTR_RO(grip);

static ssize_t grip_raw_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	u8 raw[4];
	int ret;

	guard(mutex)(&data->lock);
	ret = a96t356_read(data, A96T356_SAR_RAWDATA, raw, sizeof(raw));
	if (ret)
		return ret;
	return sysfs_emit(buf, "%u,%u\n", get_unaligned_be16(raw),
			  get_unaligned_be16(raw + 2));
}
static DEVICE_ATTR_RO(grip_raw);

static ssize_t grip_baseline_show(struct device *dev, struct device_attribute *attr,
				  char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	u8 baseline[2];
	int ret;

	guard(mutex)(&data->lock);
	ret = a96t356_read(data, A96T356_SAR_BASELINE, baseline, sizeof(baseline));
	if (ret)
		return ret;
	return sysfs_emit(buf, "%u\n", get_unaligned_be16(baseline));
}
static DEVICE_ATTR_RO(grip_baseline);

static ssize_t grip_threshold_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	u8 threshold[4], noise[2];
	int ret;

	guard(mutex)(&data->lock);
	ret = a96t356_read(data, A96T356_SAR_THRESHOLD, threshold, sizeof(threshold));
	if (ret)
		return ret;
	ret = a96t356_read(data, A96T356_SAR_NOISE_THRESHOLD, noise, sizeof(noise));
	if (ret)
		return ret;

	return sysfs_emit(buf, "%u,%u,%u\n", get_unaligned_be16(threshold),
			  get_unaligned_be16(threshold + 2), get_unaligned_be16(noise));
}
static DEVICE_ATTR_RO(grip_threshold);

static ssize_t grip_check_show(struct device *dev, struct device_attribute *attr,
				char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(data->near));
}
static DEVICE_ATTR_RO(grip_check);

static ssize_t grip_sw_reset_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	bool reset;
	int ret;

	ret = kstrtobool(buf, &reset);
	if (ret)
		return ret;
	if (!reset)
		return -EINVAL;

	guard(mutex)(&data->lock);
	ret = a96t356_command(data, A96T356_SW_RESET, false);
	if (ret)
		return ret;
	data->near = false;
	msleep(35);
	return count;
}
static DEVICE_ATTR(grip_sw_reset, 0220, NULL, grip_sw_reset_store);

static ssize_t grip_sw_reset_ready_show(struct device *dev, struct device_attribute *attr,
					char *buf)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	u8 status;
	int attempt, ret;

	/* Firmware reports CMD_ON once the calibration triggered by reset ends. */
	msleep(500);
	for (attempt = 0; attempt < 10; attempt++) {
		scoped_guard(mutex, &data->lock)
			ret = a96t356_read(data, A96T356_SW_RESET, &status, 1);
		if (!ret && status == A96T356_CMD_ON)
			return sysfs_emit(buf, "1\n");
		msleep(100);
	}
	return -ETIMEDOUT;
}
static DEVICE_ATTR_RO(grip_sw_reset_ready);

static ssize_t grip_earjack_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	bool inserted;
	int ret;

	ret = kstrtobool(buf, &inserted);
	if (ret)
		return ret;

	guard(mutex)(&data->lock);
	ret = a96t356_command(data, A96T356_SAR_MODE, inserted);
	if (ret)
		return ret;
	data->earjack = inserted;
	msleep(40);
	return count;
}
static DEVICE_ATTR(grip_earjack, 0220, NULL, grip_earjack_store);

static struct attribute *a96t356_sensor_attrs[] = {
	&dev_attr_grip_sar_enable.attr,
	&dev_attr_vendor.attr,
	&dev_attr_name.attr,
	&dev_attr_grip_firm_version_phone.attr,
	&dev_attr_grip_firm_version_panel.attr,
	&dev_attr_grip_firm_update.attr,
	&dev_attr_grip_firm_update_status.attr,
	&dev_attr_grip.attr,
	&dev_attr_grip_raw.attr,
	&dev_attr_grip_baseline.attr,
	&dev_attr_grip_threshold.attr,
	&dev_attr_grip_check.attr,
	&dev_attr_grip_sw_reset.attr,
	&dev_attr_grip_sw_reset_ready.attr,
	&dev_attr_grip_earjack.attr,
	&dev_attr_motion.attr,
	&dev_attr_unknown_state.attr,
	&dev_attr_noti_enable.attr,
	NULL,
};
ATTRIBUTE_GROUPS(a96t356_sensor);

static struct attribute *a96t356_input_attrs[] = {
	&dev_attr_enable.attr,
	NULL,
};
ATTRIBUTE_GROUPS(a96t356_input);

static void a96t356_remove_sensor(void *arg)
{
	device_unregister(arg);
}

static void a96t356_remove_link(void *arg)
{
	struct a96t356 *data = arg;

	sysfs_remove_link(&a96t356_links->kobj, data->name);
}

static void a96t356_quiesce(void *arg)
{
	struct a96t356 *data = arg;

	guard(mutex)(&data->lock);
	data->removing = true;
	if (data->wake_irq) {
		disable_irq_wake(data->client->irq);
		data->wake_irq = false;
	}
	if (data->enabled) {
		data->enabled = false;
		disable_irq_nosync(data->client->irq);
	}
	a96t356_command(data, A96T356_SAR_ENABLE, false);
	device_init_wakeup(&data->client->dev, false);
}

static void a96t356_shutdown(struct i2c_client *client)
{
	a96t356_quiesce(i2c_get_clientdata(client));
}

static void a96t356_remove(struct i2c_client *client)
{
	struct a96t356 *data = i2c_get_clientdata(client);

	guard(mutex)(&a96t356_devices_lock);
	list_del_init(&data->node);
}

static int a96t356_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct device *sensor;
	struct a96t356 *data;
	u8 model;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;
	if (client->addr != A96T356_MAIN_ADDR && client->addr != A96T356_SUB_ADDR)
		return -ENODEV;
	if (client->irq <= 0)
		return dev_err_probe(dev, -EINVAL, "missing grip IRQ\n");

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->client = client;
	data->motion = true;
	INIT_LIST_HEAD(&data->node);
	ret = device_property_read_string(dev, "label", &data->name);
	if (ret)
		return dev_err_probe(dev, ret, "missing sensor label\n");

	ret = devm_mutex_init(dev, &data->lock);
	if (ret)
		return ret;
	i2c_set_clientdata(client, data);

	data->supply = devm_regulator_get(dev, "vdd");
	if (IS_ERR(data->supply))
		return dev_err_probe(dev, PTR_ERR(data->supply), "failed to get the grip supply\n");

	ret = a96t356_power(data, true);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable the grip supply\n");
	ret = devm_add_action_or_reset(dev, a96t356_power_off, data);
	if (ret)
		return ret;

	/* Normal firmware needs longer to start than the bootloader. */
	msleep(150);

	ret = a96t356_read(data, A96T356_MODEL, &model, 1);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read sensor model\n");

	if (model != a96t356_model_expected(data))
		return dev_err_probe(dev, -ENODEV, "unexpected sensor model %#x\n", model);

	ret = a96t356_command(data, A96T356_SAR_ENABLE, false);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize sensor mode\n");

	data->input = devm_input_allocate_device(dev);
	data->notifier = devm_input_allocate_device(dev);
	if (!data->input || !data->notifier)
		return -ENOMEM;

	data->input->name = data->name;
	data->input->id.bustype = BUS_I2C;
	data->input->dev.groups = a96t356_input_groups;
	input_set_drvdata(data->input, data);
	input_set_capability(data->input, EV_REL, REL_MISC);
	input_set_capability(data->input, EV_REL, REL_X);

	data->notifier->name = "grip_notifier";
	data->notifier->id.bustype = BUS_I2C;
	input_set_capability(data->notifier, EV_REL, REL_X);

	ret = devm_request_threaded_irq(dev, client->irq, NULL, a96t356_irq,
					IRQF_ONESHOT | IRQF_NO_AUTOEN, data->name, data);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request grip IRQ\n");

	ret = device_init_wakeup(dev, true);
	if (ret)
		return ret;

	ret = input_register_device(data->notifier);
	if (ret)
		goto quiesce;
	ret = input_register_device(data->input);
	if (ret)
		goto quiesce;

	ret = devm_add_action_or_reset(dev, a96t356_quiesce, data);
	if (ret)
		return ret;

	ret = sysfs_create_link(&a96t356_links->kobj, &data->input->dev.kobj, data->name);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, a96t356_remove_link, data);
	if (ret)
		return ret;

	sensor = device_create_with_groups(a96t356_sensors, dev, 0, data,
					   a96t356_sensor_groups, "%s", data->name);
	if (IS_ERR(sensor))
		return PTR_ERR(sensor);
	ret = devm_add_action_or_reset(dev, a96t356_remove_sensor, sensor);
	if (ret)
		return ret;

	scoped_guard(mutex, &a96t356_devices_lock)
		list_add_tail(&data->node, &a96t356_devices);
	return 0;

quiesce:
	a96t356_quiesce(data);
	return ret;
}

static int a96t356_suspend(struct device *dev)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	int ret;

	guard(mutex)(&data->lock);
	ret = a96t356_command(data, A96T356_SAR_MODE, true);
	if (ret)
		return ret;

	/* Wait for the mode transition before arming the wake interrupt. */
	msleep(40);
	if (data->enabled && device_may_wakeup(dev)) {
		ret = enable_irq_wake(data->client->irq);
		data->wake_irq = !ret;
		if (ret && !data->earjack)
			a96t356_command(data, A96T356_SAR_MODE, false);
	}
	if (!ret)
		data->suspended = true;
	return ret;
}

static int a96t356_resume(struct device *dev)
{
	struct a96t356 *data = dev_get_drvdata(dev);
	int ret;

	guard(mutex)(&data->lock);
	if (data->wake_irq) {
		disable_irq_wake(data->client->irq);
		data->wake_irq = false;
	}
	ret = a96t356_command(data, A96T356_SAR_MODE, data->earjack);
	if (!ret)
		msleep(40);
	data->suspended = false;
	return ret;
}
static DEFINE_SIMPLE_DEV_PM_OPS(a96t356_pm, a96t356_suspend, a96t356_resume);

static const struct of_device_id a96t356_of_match[] = {
	{ .compatible = "abov,a96t356" },
	{ }
};
MODULE_DEVICE_TABLE(of, a96t356_of_match);

static struct i2c_driver a96t356_driver = {
	.driver = {
		.name = "a96t356",
		.of_match_table = a96t356_of_match,
		.pm = pm_sleep_ptr(&a96t356_pm),
	},
	.probe = a96t356_probe,
	.remove = a96t356_remove,
	.shutdown = a96t356_shutdown,
};

static int __init a96t356_init(void)
{
	int ret;

	a96t356_sensors = class_create("sensors");
	if (IS_ERR(a96t356_sensors))
		return PTR_ERR(a96t356_sensors);

	a96t356_events = class_create("sensor_event");
	if (IS_ERR(a96t356_events)) {
		ret = PTR_ERR(a96t356_events);
		goto destroy_sensors;
	}

	a96t356_links = device_create(a96t356_events, NULL, 0, NULL, "symlink");
	if (IS_ERR(a96t356_links)) {
		ret = PTR_ERR(a96t356_links);
		goto destroy_events;
	}

	ret = i2c_add_driver(&a96t356_driver);
	if (!ret)
		return 0;

	device_unregister(a96t356_links);
destroy_events:
	class_destroy(a96t356_events);
destroy_sensors:
	class_destroy(a96t356_sensors);
	return ret;
}
module_init(a96t356_init);

static void __exit a96t356_exit(void)
{
	i2c_del_driver(&a96t356_driver);
	device_unregister(a96t356_links);
	class_destroy(a96t356_events);
	class_destroy(a96t356_sensors);
}
module_exit(a96t356_exit);

MODULE_DESCRIPTION("ABOV A96T356 grip sensor");
MODULE_LICENSE("GPL");
