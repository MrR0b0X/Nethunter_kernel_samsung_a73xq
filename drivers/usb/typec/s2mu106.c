// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S2MU106 USB Type-C connector status.
 *
 * The CC monitor registers and Rp encodings come from the Samsung S2MU106
 * USB-PD driver. Reading these registers leaves the firmware's port and
 * charging configuration intact.
 */

#include <linux/bitfield.h>
#include <linux/devm-helpers.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/usb/typec.h>
#include <linux/workqueue.h>

#define S2MU106_REG_PLUG_MON1		0xb3
#define S2MU106_REG_PLUG_MON2		0xb4
#define S2MU106_REG_PLUG_FSM_MON		0xb7
#define S2MU106_CC1			GENMASK(2, 0)
#define S2MU106_CC2			GENMASK(5, 3)
#define S2MU106_CC_SHORT		1
#define S2MU106_PLUG_POWER_ROLE		GENMASK(3, 1)
#define S2MU106_ATTACHED_SINK		3
#define S2MU106_RP_DEFAULT		1
#define S2MU106_RP_1_5A			3
#define S2MU106_RP_3_0A			7
#define S2MU106_POLL_INTERVAL		HZ

struct s2mu106_typec {
	struct i2c_client *client;
	struct typec_port *port;
	struct typec_partner *partner;
	struct delayed_work poll;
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

static void s2mu106_update_port(struct s2mu106_typec *tc)
{
	struct typec_partner_desc desc = {};
	int status, cc, monitor;

	status = i2c_smbus_read_byte_data(tc->client, S2MU106_REG_PLUG_MON2);
	if (status < 0)
		return;

	if (FIELD_GET(S2MU106_PLUG_POWER_ROLE, status) != S2MU106_ATTACHED_SINK)
		goto detach;

	monitor = i2c_smbus_read_byte_data(tc->client, S2MU106_REG_PLUG_MON1);
	if (monitor < 0)
		return;
	/* Samsung uses the raw CC comparators to check for a VBUS short. */
	if (FIELD_GET(S2MU106_CC1, monitor) == S2MU106_CC_SHORT ||
	    FIELD_GET(S2MU106_CC2, monitor) == S2MU106_CC_SHORT)
		goto detach;

	cc = i2c_smbus_read_byte_data(tc->client, S2MU106_REG_PLUG_FSM_MON);
	if (cc < 0)
		return;
	s2mu106_update_cc(tc, cc);

	if (tc->partner)
		return;
	tc->partner = typec_register_partner(tc->port, &desc);
	if (IS_ERR(tc->partner)) {
		dev_warn_ratelimited(&tc->client->dev, "cannot register partner: %ld\n",
				     PTR_ERR(tc->partner));
		tc->partner = NULL;
	}
	return;

detach:
	typec_unregister_partner(tc->partner);
	tc->partner = NULL;
	s2mu106_update_cc(tc, 0);
}

static void s2mu106_typec_poll(struct work_struct *work)
{
	struct s2mu106_typec *tc = container_of(to_delayed_work(work),
					       struct s2mu106_typec, poll);

	s2mu106_update_port(tc);
	queue_delayed_work(system_freezable_wq, &tc->poll, S2MU106_POLL_INTERVAL);
}

static void s2mu106_typec_unregister(void *data)
{
	struct s2mu106_typec *tc = data;

	typec_unregister_partner(tc->partner);
	typec_unregister_port(tc->port);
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
	tc->port = typec_register_port(dev, &cap);
	fwnode_handle_put(cap.fwnode);
	if (IS_ERR(tc->port))
		return dev_err_probe(dev, PTR_ERR(tc->port), "cannot register port\n");

	ret = devm_add_action_or_reset(dev, s2mu106_typec_unregister, tc);
	if (ret)
		return ret;
	ret = devm_delayed_work_autocancel(dev, &tc->poll, s2mu106_typec_poll);
	if (ret)
		return ret;

	queue_delayed_work(system_freezable_wq, &tc->poll, 0);
	return 0;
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
};
module_i2c_driver(s2mu106_typec_driver);

MODULE_DESCRIPTION("Samsung S2MU106 USB Type-C connector status");
MODULE_LICENSE("GPL");
