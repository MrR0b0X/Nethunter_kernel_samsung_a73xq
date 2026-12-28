// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S2MU106 USB Type-C connector and USB-only dual-role operation.
 *
 * The CC registers and normal DRP configuration come from the Samsung
 * S2MU106 USB-PD driver.
 */

#include <linux/bitfield.h>
#include <linux/devm-helpers.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/pm_wakeirq.h>
#include <linux/pm_wakeup.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/string.h>
#include <linux/usb/role.h>
#include <linux/usb/typec.h>
#include <linux/workqueue.h>

#define S2MU106_REG_PD_CTRL		0x01
#define S2MU106_PD_LPM			BIT(1)
#define S2MU106_REG_ANALOG_OTP_0A	0x0a
#define S2MU106_CC_OVP_ENABLE		BIT(7)
#define S2MU106_REG_PLUG_CTRL_PORT	0x18
#define S2MU106_PORT_MODE		GENMASK(1, 0)
#define S2MU106_PORT_SINK		0x02
#define S2MU106_PORT_DRP		0x03
#define S2MU106_PORT_RP			GENMASK(5, 4)
#define S2MU106_PORT_RP_DEFAULT		0x10
#define S2MU106_REG_PLUG_CTRL_RPRD	0x27
#define S2MU106_RPRD_MANUAL		(BIT(7) | BIT(3) | BIT(2))
#define S2MU106_REG_PLUG_MON1		0xb3
#define S2MU106_REG_PLUG_MON2		0xb4
#define S2MU106_REG_PLUG_FSM_MON		0xb7
#define S2MU106_REG_INT_MASK0		0x3e
#define S2MU106_REG_INT_STATUS0		0xe0
#define S2MU106_INT_REGS			7
#define S2MU106_INT4_ATTACH		BIT(5)
#define S2MU106_INT4_DETACH		BIT(4)
#define S2MU106_CC1			GENMASK(2, 0)
#define S2MU106_CC2			GENMASK(5, 3)
#define S2MU106_CC_OPEN			0
#define S2MU106_CC_RD			2
#define S2MU106_CC_RA			4
#define S2MU106_CC_SHORT		1
#define S2MU106_PLUG_POWER_ROLE		GENMASK(3, 1)
#define S2MU106_ATTACHED_SOURCE		5
#define S2MU106_ATTACHED_SINK		3
#define S2MU106_RP_DEFAULT		1
#define S2MU106_RP_1_5A			3
#define S2MU106_RP_3_0A			7
#define S2MU106_POLL_INTERVAL		HZ
#define S2MU106_OTG_POLL_MS		100
#define S2MU106_PENDING_DETACH		0

static bool s2mu106_charger_boot __ro_after_init;

#ifndef MODULE
static int __init s2mu106_parse_boot_mode(char *mode)
{
	s2mu106_charger_boot = mode && !strncmp(mode, "charger", 7);
	return 0;
}
early_param("androidboot.mode", s2mu106_parse_boot_mode);
#endif

enum s2mu106_port_reg {
	S2MU106_BOOT_PD_CTRL,
	S2MU106_BOOT_RPRD,
	S2MU106_BOOT_PORT,
	S2MU106_BOOT_OVP,
};

static const u8 s2mu106_drp_regs[] = {
	[S2MU106_BOOT_PD_CTRL] = S2MU106_REG_PD_CTRL,
	[S2MU106_BOOT_RPRD] = S2MU106_REG_PLUG_CTRL_RPRD,
	[S2MU106_BOOT_PORT] = S2MU106_REG_PLUG_CTRL_PORT,
	[S2MU106_BOOT_OVP] = S2MU106_REG_ANALOG_OTP_0A,
};

struct s2mu106_typec {
	struct i2c_client *client;
	struct typec_port *port;
	struct typec_partner *partner;
	struct delayed_work poll;
	struct regulator *vbus;
	struct usb_role_switch *role_switch;
	enum usb_role usb_role;
	unsigned long events;
	u8 boot_drp[ARRAY_SIZE(s2mu106_drp_regs)];
	bool restore_drp;
	bool vbus_on;
	bool source_fault;
	u8 boot_irq_masks[S2MU106_INT_REGS];
	bool restore_irq_masks;
};

static bool s2mu106_valid_rp(unsigned int cc)
{
	return cc == S2MU106_RP_DEFAULT || cc == S2MU106_RP_1_5A ||
	       cc == S2MU106_RP_3_0A;
}

static void s2mu106_update_cc(struct s2mu106_typec *tc, unsigned int cc)
{
	unsigned int cc1 = FIELD_GET(S2MU106_CC1, cc);
	unsigned int cc2 = FIELD_GET(S2MU106_CC2, cc);
	enum typec_orientation orientation = TYPEC_ORIENTATION_NONE;
	enum typec_pwr_opmode mode = TYPEC_PWR_MODE_USB;
	bool rp_on_cc1 = s2mu106_valid_rp(cc1);
	bool rp_on_cc2 = s2mu106_valid_rp(cc2);
	unsigned int rp;

	if (rp_on_cc1 != rp_on_cc2) {
		orientation = rp_on_cc1 ? TYPEC_ORIENTATION_NORMAL : TYPEC_ORIENTATION_REVERSE;
		rp = rp_on_cc1 ? cc1 : cc2;
		if (rp == S2MU106_RP_1_5A)
			mode = TYPEC_PWR_MODE_1_5A;
		else if (rp == S2MU106_RP_3_0A)
			mode = TYPEC_PWR_MODE_3_0A;
	}

	typec_set_orientation(tc->port, orientation);
	typec_set_pwr_opmode(tc->port, mode);
}

static int s2mu106_set_usb_role(struct s2mu106_typec *tc, enum usb_role role)
{
	int ret;

	if (!tc->role_switch || role == tc->usb_role)
		return 0;
	ret = usb_role_switch_set_role(tc->role_switch, role);
	if (!ret)
		tc->usb_role = role;
	return ret;
}

static int s2mu106_leave_source(struct s2mu106_typec *tc)
{
	int ret = 0, role_ret;

	if (tc->vbus_on) {
		ret = regulator_disable(tc->vbus);
		if (!ret)
			tc->vbus_on = false;
	}
	role_ret = s2mu106_set_usb_role(tc, USB_ROLE_DEVICE);
	if (!tc->vbus_on && tc->usb_role != USB_ROLE_HOST)
		pm_relax(&tc->client->dev);
	return ret ?: role_ret;
}

static void s2mu106_report_detach(struct s2mu106_typec *tc)
{
	if (tc->partner) {
		typec_unregister_partner(tc->partner);
		tc->partner = NULL;
	}
	s2mu106_update_cc(tc, 0);
	typec_set_data_role(tc->port, TYPEC_DEVICE);
	typec_set_pwr_role(tc->port, TYPEC_SINK);
}

static void s2mu106_report_partner(struct s2mu106_typec *tc)
{
	struct typec_partner_desc desc = {};
	struct typec_partner *partner;

	if (tc->partner)
		return;
	partner = typec_register_partner(tc->port, &desc);
	if (IS_ERR(partner)) {
		dev_warn_ratelimited(&tc->client->dev, "cannot register partner: %ld\n",
				     PTR_ERR(partner));
		return;
	}
	tc->partner = partner;
}

static int s2mu106_source_orientation(unsigned int monitor)
{
	unsigned int cc1 = FIELD_GET(S2MU106_CC1, monitor);
	unsigned int cc2 = FIELD_GET(S2MU106_CC2, monitor);

	if (cc1 == S2MU106_CC_RD && (cc2 == S2MU106_CC_OPEN || cc2 == S2MU106_CC_RA))
		return TYPEC_ORIENTATION_NORMAL;
	if (cc2 == S2MU106_CC_RD && (cc1 == S2MU106_CC_OPEN || cc1 == S2MU106_CC_RA))
		return TYPEC_ORIENTATION_REVERSE;
	return TYPEC_ORIENTATION_NONE;
}

static int s2mu106_update_source(struct s2mu106_typec *tc, int orientation)
{
	unsigned int flags;
	int status, monitor, ret;
	bool was_host = tc->usb_role == USB_ROLE_HOST;

	if (tc->source_fault || orientation == TYPEC_ORIENTATION_NONE)
		return -EACCES;

	if (!tc->vbus_on) {
		ret = regulator_enable(tc->vbus);
		if (ret)
			return ret;
		tc->vbus_on = true;
		pm_stay_awake(&tc->client->dev);

		/* Preflight takes several measurements, so verify the same Rd again. */
		status = i2c_smbus_read_byte_data(tc->client, S2MU106_REG_PLUG_MON2);
		if (status < 0)
			return status;
		monitor = i2c_smbus_read_byte_data(tc->client, S2MU106_REG_PLUG_MON1);
		if (monitor < 0)
			return monitor;
		if (FIELD_GET(S2MU106_PLUG_POWER_ROLE, status) != S2MU106_ATTACHED_SOURCE ||
		    s2mu106_source_orientation(monitor) != orientation ||
		    test_bit(S2MU106_PENDING_DETACH, &tc->events))
			return -ENOTCONN;
	}

	ret = regulator_get_error_flags(tc->vbus, &flags);
	if (ret)
		return ret;
	if (flags)
		return -EIO;
	ret = s2mu106_set_usb_role(tc, USB_ROLE_HOST);
	if (ret)
		return ret;

	if (!was_host)
		s2mu106_report_detach(tc);
	typec_set_orientation(tc->port, orientation);
	typec_set_pwr_opmode(tc->port, TYPEC_PWR_MODE_USB);
	typec_set_pwr_role(tc->port, TYPEC_SOURCE);
	typec_set_data_role(tc->port, TYPEC_HOST);
	s2mu106_report_partner(tc);
	return 0;
}

static void s2mu106_update_port(struct s2mu106_typec *tc)
{
	int status, cc, monitor, ret;

	if (test_and_clear_bit(S2MU106_PENDING_DETACH, &tc->events)) {
		if (s2mu106_leave_source(tc))
			goto fault;
		s2mu106_report_detach(tc);
		tc->source_fault = false;
	}

	status = i2c_smbus_read_byte_data(tc->client, S2MU106_REG_PLUG_MON2);
	if (status < 0)
		goto read_fault;
	status = FIELD_GET(S2MU106_PLUG_POWER_ROLE, status);

	if (status != S2MU106_ATTACHED_SOURCE) {
		if (tc->usb_role == USB_ROLE_HOST)
			s2mu106_report_detach(tc);
		if (s2mu106_leave_source(tc))
			goto fault;
		tc->source_fault = false;
	}
	if (status != S2MU106_ATTACHED_SINK && (!tc->vbus || status != S2MU106_ATTACHED_SOURCE))
		goto detach;

	monitor = i2c_smbus_read_byte_data(tc->client, S2MU106_REG_PLUG_MON1);
	if (monitor < 0)
		goto read_fault;
	/* A raw Rp comparator in an attached port indicates a VBUS/CC short. */
	if (FIELD_GET(S2MU106_CC1, monitor) == S2MU106_CC_SHORT ||
	    FIELD_GET(S2MU106_CC2, monitor) == S2MU106_CC_SHORT)
		goto fault;
	if (status == S2MU106_ATTACHED_SOURCE) {
		if (tc->source_fault)
			goto detach;
		ret = s2mu106_update_source(tc, s2mu106_source_orientation(monitor));
		if (!ret)
			return;
		if (ret == -EBUSY && !tc->vbus_on)
			goto detach;
		dev_warn_ratelimited(&tc->client->dev, "USB source unavailable: %d\n", ret);
		goto fault;
	}

	cc = i2c_smbus_read_byte_data(tc->client, S2MU106_REG_PLUG_FSM_MON);
	if (cc < 0)
		return;
	s2mu106_update_cc(tc, cc);
	typec_set_data_role(tc->port, TYPEC_DEVICE);
	typec_set_pwr_role(tc->port, TYPEC_SINK);
	s2mu106_report_partner(tc);
	return;

read_fault:
	if (!tc->vbus_on && tc->usb_role != USB_ROLE_HOST)
		return;
fault:
	tc->source_fault = true;
detach:
	if (s2mu106_leave_source(tc))
		dev_err_ratelimited(&tc->client->dev, "cannot stop USB host mode\n");
	s2mu106_report_detach(tc);
}

static void s2mu106_typec_poll(struct work_struct *work)
{
	struct s2mu106_typec *tc = container_of(to_delayed_work(work),
					       struct s2mu106_typec, poll);
	unsigned long interval = S2MU106_POLL_INTERVAL;

	s2mu106_update_port(tc);
	if (tc->vbus_on || tc->usb_role == USB_ROLE_HOST)
		interval = msecs_to_jiffies(S2MU106_OTG_POLL_MS);
	queue_delayed_work(system_freezable_wq, &tc->poll, interval);
}

static int s2mu106_typec_read_irqs(struct i2c_client *client, u8 *status)
{
	int ret;

	/* Reading all status bytes acknowledges the controller interrupt. */
	ret = i2c_smbus_read_i2c_block_data(client, S2MU106_REG_INT_STATUS0,
					  S2MU106_INT_REGS, status);
	if (ret < 0)
		return ret;
	return ret == S2MU106_INT_REGS ? 0 : -EIO;
}

static irqreturn_t s2mu106_typec_irq(int irq, void *data)
{
	struct s2mu106_typec *tc = data;
	u8 status[S2MU106_INT_REGS];

	if (s2mu106_typec_read_irqs(tc->client, status))
		return IRQ_NONE;
	if (status[4] & S2MU106_INT4_DETACH)
		set_bit(S2MU106_PENDING_DETACH, &tc->events);
	if (status[4] & (S2MU106_INT4_ATTACH | S2MU106_INT4_DETACH))
		mod_delayed_work(system_freezable_wq, &tc->poll, 0);
	return memchr_inv(status, 0, sizeof(status)) ? IRQ_HANDLED : IRQ_NONE;
}

static void s2mu106_typec_restore_irqs(void *data)
{
	struct s2mu106_typec *tc = data;
	int ret;

	if (!tc->restore_irq_masks)
		return;
	ret = i2c_smbus_write_i2c_block_data(tc->client, S2MU106_REG_INT_MASK0,
					   sizeof(tc->boot_irq_masks), tc->boot_irq_masks);
	if (ret)
		dev_warn(&tc->client->dev, "cannot restore interrupt masks: %d\n", ret);
	else
		tc->restore_irq_masks = false;
}

static int s2mu106_typec_init_irq(struct s2mu106_typec *tc)
{
	struct i2c_client *client = tc->client;
	struct device *dev = &client->dev;
	u8 pending[S2MU106_INT_REGS];
	u8 masks[S2MU106_INT_REGS];
	int ret;

	if (client->irq <= 0)
		return 0;
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_I2C_BLOCK)) {
		dev_warn(dev, "block transfers unavailable, polling the connector\n");
		return 0;
	}

	ret = i2c_smbus_read_i2c_block_data(client, S2MU106_REG_INT_MASK0,
					  sizeof(tc->boot_irq_masks), tc->boot_irq_masks);
	if (ret < 0)
		return ret;
	if (ret != sizeof(tc->boot_irq_masks))
		return -EIO;

	ret = devm_add_action_or_reset(dev, s2mu106_typec_restore_irqs, tc);
	if (ret)
		return ret;
	tc->restore_irq_masks = true;
	memset(masks, 0xff, sizeof(masks));
	masks[4] &= ~(S2MU106_INT4_ATTACH | S2MU106_INT4_DETACH);
	ret = i2c_smbus_write_i2c_block_data(client, S2MU106_REG_INT_MASK0, sizeof(masks), masks);
	if (ret)
		return ret;
	ret = s2mu106_typec_read_irqs(client, pending);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, client->irq, NULL, s2mu106_typec_irq,
					IRQF_ONESHOT, dev_name(dev), tc);
	if (ret)
		return ret;
	if (!device_property_read_bool(dev, "wakeup-source"))
		return 0;
	ret = devm_device_init_wakeup(dev);
	if (!ret)
		ret = devm_pm_set_wake_irq(dev, client->irq);
	if (ret)
		dev_warn(dev, "connector IRQ cannot wake the device: %d\n", ret);
	return 0;
}

static void s2mu106_restore_drp(struct s2mu106_typec *tc)
{
	int ret;
	bool restored = true;

	if (!tc->restore_drp)
		return;
	for (int i = ARRAY_SIZE(s2mu106_drp_regs) - 1; i >= 0; i--) {
		if (s2mu106_charger_boot && i != S2MU106_BOOT_PORT)
			continue;
		ret = i2c_smbus_write_byte_data(tc->client, s2mu106_drp_regs[i], tc->boot_drp[i]);
		if (ret) {
			dev_warn(&tc->client->dev, "cannot restore port register %#x: %d\n",
				 s2mu106_drp_regs[i], ret);
			restored = false;
		}
	}
	if (restored)
		tc->restore_drp = false;
}

static int s2mu106_init_port_mode(struct s2mu106_typec *tc)
{
	struct i2c_client *client = tc->client;
	u8 port_ctrl, rprd, pd_ctrl;
	int ret;

	for (size_t i = 0; i < ARRAY_SIZE(s2mu106_drp_regs); i++) {
		if (s2mu106_charger_boot && i != S2MU106_BOOT_PORT)
			continue;
		ret = i2c_smbus_read_byte_data(client, s2mu106_drp_regs[i]);
		if (ret < 0)
			return ret;
		tc->boot_drp[i] = ret;
	}
	tc->restore_drp = true;
	if (s2mu106_charger_boot) {
		port_ctrl = tc->boot_drp[S2MU106_BOOT_PORT] & ~S2MU106_PORT_MODE;
		port_ctrl |= S2MU106_PORT_SINK;
		return i2c_smbus_write_byte_data(client, S2MU106_REG_PLUG_CTRL_PORT, port_ctrl);
	}

	port_ctrl = tc->boot_drp[S2MU106_BOOT_PORT] & ~(S2MU106_PORT_MODE | S2MU106_PORT_RP);
	port_ctrl |= S2MU106_PORT_DRP | S2MU106_PORT_RP_DEFAULT;
	rprd = tc->boot_drp[S2MU106_BOOT_RPRD] & ~S2MU106_RPRD_MANUAL;
	pd_ctrl = tc->boot_drp[S2MU106_BOOT_PD_CTRL] & ~S2MU106_PD_LPM;

	ret = i2c_smbus_write_byte_data(client, S2MU106_REG_ANALOG_OTP_0A,
					tc->boot_drp[S2MU106_BOOT_OVP] | S2MU106_CC_OVP_ENABLE);
	if (!ret)
		ret = i2c_smbus_write_byte_data(client, S2MU106_REG_PLUG_CTRL_RPRD, rprd);
	if (!ret)
		ret = i2c_smbus_write_byte_data(client, S2MU106_REG_PLUG_CTRL_PORT, port_ctrl);
	if (!ret)
		ret = i2c_smbus_write_byte_data(client, S2MU106_REG_PD_CTRL, pd_ctrl);
	return ret;
}

static void s2mu106_typec_unregister(void *data)
{
	struct s2mu106_typec *tc = data;

	if (s2mu106_leave_source(tc))
		dev_err(&tc->client->dev, "cannot stop USB host mode\n");
	s2mu106_restore_drp(tc);
	typec_unregister_partner(tc->partner);
	typec_unregister_port(tc->port);
	usb_role_switch_put(tc->role_switch);
}

static int s2mu106_typec_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct typec_capability cap = {
		.type = TYPEC_PORT_SNK,
		.data = TYPEC_PORT_UFP,
		.revision = USB_TYPEC_REV_1_2,
		.prefer_role = TYPEC_NO_PREFERRED_ROLE,
		.orientation_aware = true,
	};
	struct s2mu106_typec *tc;
	bool dual_role;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA))
		return -EOPNOTSUPP;

	ret = i2c_smbus_read_byte_data(client, S2MU106_REG_PLUG_MON2);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot read connector status\n");

	tc = devm_kzalloc(dev, sizeof(*tc), GFP_KERNEL);
	if (!tc)
		return -ENOMEM;
	tc->client = client;

	cap.fwnode = device_get_named_child_node(dev, "connector");
	if (!cap.fwnode)
		return dev_err_probe(dev, -ENODEV, "no connector node\n");
	dual_role = fwnode_property_match_string(cap.fwnode, "power-role", "dual") >= 0;
	if (dual_role && !s2mu106_charger_boot) {
		tc->vbus = devm_regulator_get(dev, "vbus");
		if (IS_ERR(tc->vbus)) {
			ret = dev_err_probe(dev, PTR_ERR(tc->vbus), "cannot get OTG VBUS\n");
			goto put_connector;
		}
		tc->role_switch = fwnode_usb_role_switch_get(cap.fwnode);
		if (IS_ERR_OR_NULL(tc->role_switch)) {
			ret = dev_err_probe(dev, tc->role_switch ? PTR_ERR(tc->role_switch) :
					    -EPROBE_DEFER, "cannot get USB role switch\n");
			goto put_connector;
		}
		cap.type = TYPEC_PORT_DRP;
		cap.data = TYPEC_PORT_DRD;
	}

	tc->port = typec_register_port(dev, &cap);
	fwnode_handle_put(cap.fwnode);
	if (IS_ERR(tc->port)) {
		usb_role_switch_put(tc->role_switch);
		return dev_err_probe(dev, PTR_ERR(tc->port), "cannot register port\n");
	}

	ret = devm_add_action_or_reset(dev, s2mu106_typec_unregister, tc);
	if (ret)
		return ret;
	ret = devm_delayed_work_autocancel(dev, &tc->poll, s2mu106_typec_poll);
	if (ret)
		return ret;
	if (dual_role) {
		ret = s2mu106_init_port_mode(tc);
		if (ret)
			return dev_err_probe(dev, ret, "cannot configure the Type-C port\n");
	}
	ret = s2mu106_typec_init_irq(tc);
	if (ret)
		return dev_err_probe(dev, ret, "cannot configure connector IRQ\n");

	i2c_set_clientdata(client, tc);
	queue_delayed_work(system_freezable_wq, &tc->poll, 0);
	return 0;

put_connector:
	fwnode_handle_put(cap.fwnode);
	return ret;
}

static void s2mu106_typec_shutdown(struct i2c_client *client)
{
	struct s2mu106_typec *tc = i2c_get_clientdata(client);

	if (tc->restore_irq_masks)
		disable_irq(client->irq);
	cancel_delayed_work_sync(&tc->poll);
	if (s2mu106_leave_source(tc))
		dev_err(&client->dev, "cannot stop USB host mode\n");
	s2mu106_restore_drp(tc);
	s2mu106_typec_restore_irqs(tc);
}

static const struct of_device_id s2mu106_typec_of_match[] = {
	{ .compatible = "samsung,s2mu106-typec" },
	{ }
};
MODULE_DEVICE_TABLE(of, s2mu106_typec_of_match);

static struct i2c_driver s2mu106_typec_driver = {
	.driver = {
		.name = "s2mu106-typec",
		.of_match_table = s2mu106_typec_of_match,
	},
	.probe = s2mu106_typec_probe,
	.shutdown = s2mu106_typec_shutdown,
};
module_i2c_driver(s2mu106_typec_driver);

MODULE_DESCRIPTION("Samsung S2MU106 USB Type-C port driver");
MODULE_LICENSE("GPL");
