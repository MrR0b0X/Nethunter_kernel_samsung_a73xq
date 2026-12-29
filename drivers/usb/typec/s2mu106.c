// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S2MU106 USB Type-C and USB Power Delivery controller.
 *
 * The CC registers and normal DRP configuration come from the Samsung
 * S2MU106 USB-PD driver.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/pm_wakeirq.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/string.h>
#include <linux/usb/role.h>
#include <linux/usb/tcpm.h>
#include <linux/usb/typec.h>
#include <linux/workqueue.h>

#define S2MU106_REG_PD_CTRL		0x01
#define S2MU106_PD_LPM			BIT(1)
#define S2MU106_REG_ANALOG_OTP_0A	0x0a
#define S2MU106_CC_OVP_ENABLE		BIT(7)
#define S2MU106_REG_PLUG_CTRL_PORT	0x18
#define S2MU106_PORT_MODE		GENMASK(1, 0)
#define S2MU106_PORT_SOURCE		0x01
#define S2MU106_PORT_SINK		0x02
#define S2MU106_PORT_DRP		0x03
#define S2MU106_PORT_RP			GENMASK(5, 4)
#define S2MU106_PORT_RP_DEFAULT		0x10
#define S2MU106_REG_PLUG_CTRL_MSG	0x19
#define S2MU106_MSG_DATA_ROLE		BIT(5)
#define S2MU106_MSG_POWER_ROLE		BIT(6)
#define S2MU106_REG_PLUG_CTRL_RPRD	0x27
#define S2MU106_RPRD_MANUAL		(BIT(7) | BIT(3) | BIT(2))
#define S2MU106_RPRD_FSM_MANUAL		BIT(2)
#define S2MU106_RPRD_VCONN		GENMASK(6, 4)
#define S2MU106_VCONN_MANUAL		BIT(4)
#define S2MU106_VCONN_CC1		BIT(5)
#define S2MU106_VCONN_CC2		BIT(6)
#define S2MU106_REG_PLUG_CTRL_PD12	0x28
#define S2MU106_PD12_FSM		GENMASK(3, 0)
#define S2MU106_PD12_ATTACHED_SINK	2
#define S2MU106_PD12_ATTACHED_SOURCE	6
#define S2MU106_PD12_MANUAL		GENMASK(6, 4)
#define S2MU106_PD12_MANUAL_OFF		BIT(4)
#define S2MU106_PD12_MANUAL_CC1		(BIT(5) | BIT(4))
#define S2MU106_PD12_MANUAL_CC2		(BIT(6) | BIT(4))
#define S2MU106_REG_MSG_SEND_CON	0x90
#define S2MU106_MSG_SEND		BIT(0)
#define S2MU106_MSG_MANUAL		BIT(1)
#define S2MU106_MSG_HARD_RESET		0x14
#define S2MU106_MSG_HARD_EN		BIT(6)
#define S2MU106_REG_MSG_TX_HEADER	0x91
#define S2MU106_REG_PLUG_MON1		0xb3
#define S2MU106_REG_PLUG_MON2		0xb4
#define S2MU106_REG_PLUG_FSM_MON		0xb7
#define S2MU106_REG_MSG_RX_HEADER	0xc1
#define S2MU106_REG_MSG_RX_PAYLOAD	0xc3
#define S2MU106_REG_INT_MASK0		0x3e
#define S2MU106_REG_INT_STATUS0		0xe0
#define S2MU106_INT_REGS			7
#define S2MU106_INT0_GOODCRC		BIT(1)
#define S2MU106_INT2_REQUEST		BIT(3)
#define S2MU106_INT3_UNS_CMD_DATA	BIT(5)
#define S2MU106_INT4_ATTACH		BIT(5)
#define S2MU106_INT4_DETACH		BIT(4)
#define S2MU106_INT4_MSG_PASS		BIT(3)
#define S2MU106_INT4_MSG_ERROR		BIT(1)
#define S2MU106_INT5_HARD_RESET		BIT(2)
#define S2MU106_REG_ETC			0xf7
#define S2MU106_SELF_RESET		BIT(1)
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
	struct power_supply *charger;
	struct mutex pd_lock;
	struct tcpc_dev tcpc;
	struct tcpm_port *tcpm;
	enum typec_cc_polarity polarity;
	u8 pd_boot_msg;
	u8 pd_boot_pd12;
	u8 pd_role;
	int pd_status;
	int pd_cc;
	bool pd_enabled;
	bool pd_stopped;
	bool pd_rx;
	bool pd_ready;
	bool pd_vbus;
	bool pd_restore;
	bool pd_first_goodcrc;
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

static struct s2mu106_typec *s2mu106_pd_to_tc(struct tcpc_dev *tcpc)
{
	return container_of(tcpc, struct s2mu106_typec, tcpc);
}

static int s2mu106_pd_update_bits(struct s2mu106_typec *tc, u8 reg, u8 mask, u8 set)
{
	int val = i2c_smbus_read_byte_data(tc->client, reg);

	if (val < 0)
		return val;
	if ((val & mask) == set)
		return 0;
	return i2c_smbus_write_byte_data(tc->client, reg, (val & ~mask) | set);
}

static int s2mu106_pd_read_vbus(struct s2mu106_typec *tc)
{
	union power_supply_propval value;
	int ret;

	if (tc->vbus_on)
		return 1;
	ret = power_supply_get_property(tc->charger, POWER_SUPPLY_PROP_ONLINE, &value);
	return ret ?: !!value.intval;
}

static int s2mu106_pd_get_vbus(struct tcpc_dev *tcpc)
{
	struct s2mu106_typec *tc = s2mu106_pd_to_tc(tcpc);

	guard(mutex)(&tc->pd_lock);
	if (!tc->pd_ready || tc->pd_stopped)
		return 0;
	return s2mu106_pd_read_vbus(tc);
}

static int s2mu106_pd_get_current_limit(struct tcpc_dev *tcpc)
{
	return 500;
}

static int s2mu106_pd_set_current_limit(struct tcpc_dev *tcpc, u32 max_ma, u32 mv)
{
	struct s2mu106_typec *tc = s2mu106_pd_to_tc(tcpc);
	union power_supply_propval value = { .intval = max_ma * 1000 };

	return power_supply_set_property(tc->charger, POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
					 &value);
}

static bool s2mu106_pd_allow_pps_request(struct tcpc_dev *tcpc, u32 mv, u32 ma)
{
	struct s2mu106_typec *tc = s2mu106_pd_to_tc(tcpc);
	union power_supply_propval value;

	if (mv <= 5200 && ma <= 500)
		return true;

	return !power_supply_get_property(tc->charger, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
					   &value) &&
	       value.intval == POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE;
}

static enum typec_cc_status s2mu106_pd_cc_status(unsigned int cc, bool sink)
{
	if (!sink) {
		if (cc == S2MU106_CC_RD)
			return TYPEC_CC_RD;
		if (cc == S2MU106_CC_RA)
			return TYPEC_CC_RA;
		return TYPEC_CC_OPEN;
	}

	switch (cc) {
	case S2MU106_RP_DEFAULT:
		return TYPEC_CC_RP_DEF;
	case S2MU106_RP_1_5A:
		return TYPEC_CC_RP_1_5;
	case S2MU106_RP_3_0A:
		return TYPEC_CC_RP_3_0;
	default:
		return TYPEC_CC_OPEN;
	}
}

static int s2mu106_pd_get_cc(struct tcpc_dev *tcpc, enum typec_cc_status *cc1,
			     enum typec_cc_status *cc2)
{
	struct s2mu106_typec *tc = s2mu106_pd_to_tc(tcpc);
	int status, cc;
	bool sink;

	guard(mutex)(&tc->pd_lock);
	*cc1 = TYPEC_CC_OPEN;
	*cc2 = TYPEC_CC_OPEN;
	if (!tc->pd_ready || tc->pd_stopped)
		return 0;
	status = i2c_smbus_read_byte_data(tc->client, S2MU106_REG_PLUG_MON2);
	if (status < 0)
		return status;
	status = FIELD_GET(S2MU106_PLUG_POWER_ROLE, status);
	if (status != S2MU106_ATTACHED_SOURCE && status != S2MU106_ATTACHED_SINK)
		return 0;
	sink = status == S2MU106_ATTACHED_SINK;
	cc = i2c_smbus_read_byte_data(tc->client,
				      sink ? S2MU106_REG_PLUG_FSM_MON : S2MU106_REG_PLUG_MON1);
	if (cc < 0)
		return cc;

	*cc1 = s2mu106_pd_cc_status(FIELD_GET(S2MU106_CC1, cc), sink);
	*cc2 = s2mu106_pd_cc_status(FIELD_GET(S2MU106_CC2, cc), sink);
	return 0;
}

/* Select the comparator mode, leaving VCONN controlled independently. */
static int s2mu106_pd_set_port(struct s2mu106_typec *tc, u8 mode, u8 rp)
{
	int ret;

	ret = s2mu106_pd_update_bits(tc, S2MU106_REG_PLUG_CTRL_RPRD, S2MU106_RPRD_MANUAL, 0);
	if (ret)
		return ret;
	return s2mu106_pd_update_bits(tc, S2MU106_REG_PLUG_CTRL_PORT,
				      S2MU106_PORT_MODE | S2MU106_PORT_RP, mode | rp);
}

/* Samsung's in-place power role swap keeps the connected CC pin selected. */
static int s2mu106_pd_assert_role(struct s2mu106_typec *tc, bool sink)
{
	u8 setting = S2MU106_PD12_ATTACHED_SOURCE;
	u8 mask = S2MU106_PD12_FSM;
	int old, ret;

	old = i2c_smbus_read_byte_data(tc->client, S2MU106_REG_PLUG_CTRL_PD12);
	if (old < 0)
		return old;
	if (sink) {
		mask |= S2MU106_PD12_MANUAL;
		setting = S2MU106_PD12_ATTACHED_SINK |
			  (tc->polarity == TYPEC_POLARITY_CC1 ?
			   S2MU106_PD12_MANUAL_CC1 : S2MU106_PD12_MANUAL_CC2);
	}
	ret = i2c_smbus_write_byte_data(tc->client, S2MU106_REG_PLUG_CTRL_PD12,
					(old & ~mask) | setting);
	if (ret)
		return ret;
	ret = s2mu106_pd_update_bits(tc, S2MU106_REG_PLUG_CTRL_RPRD,
				     S2MU106_RPRD_FSM_MANUAL, S2MU106_RPRD_FSM_MANUAL);
	if (ret)
		i2c_smbus_write_byte_data(tc->client, S2MU106_REG_PLUG_CTRL_PD12, old);
	return ret;
}

static int s2mu106_pd_set_cc(struct tcpc_dev *tcpc, enum typec_cc_status cc)
{
	struct s2mu106_typec *tc = s2mu106_pd_to_tc(tcpc);
	int status;
	bool sink;

	guard(mutex)(&tc->pd_lock);
	if (tc->pd_stopped)
		return 0;
	if (cc == TYPEC_CC_OPEN) {
		status = s2mu106_pd_update_bits(tc, S2MU106_REG_PLUG_CTRL_PORT,
						S2MU106_PORT_MODE | S2MU106_PORT_RP,
						S2MU106_PORT_SOURCE);
		if (status)
			return status;
		return s2mu106_pd_update_bits(tc, S2MU106_REG_PLUG_CTRL_RPRD,
					      S2MU106_RPRD_MANUAL, 0);
	}
	if (!tc->pd_ready)
		return -EBUSY;
	sink = cc == TYPEC_CC_RD;
	if (!sink && cc != TYPEC_CC_RP_DEF && cc != TYPEC_CC_RP_1_5 && cc != TYPEC_CC_RP_3_0)
		return -EOPNOTSUPP;
	status = i2c_smbus_read_byte_data(tc->client, S2MU106_REG_PLUG_MON2);
	if (status < 0)
		return status;
	status = FIELD_GET(S2MU106_PLUG_POWER_ROLE, status);
	if (status == S2MU106_ATTACHED_SINK || status == S2MU106_ATTACHED_SOURCE) {
		if (sink == (status == S2MU106_ATTACHED_SINK))
			return 0;
		return s2mu106_pd_assert_role(tc, sink);
	}

	return s2mu106_pd_set_port(tc, sink ? S2MU106_PORT_SINK : S2MU106_PORT_SOURCE,
				   S2MU106_PORT_RP_DEFAULT);
}

static int s2mu106_pd_start_toggling(struct tcpc_dev *tcpc, enum typec_port_type port,
				     enum typec_cc_status cc)
{
	struct s2mu106_typec *tc = s2mu106_pd_to_tc(tcpc);

	if (port == TYPEC_PORT_SNK)
		return s2mu106_pd_set_cc(tcpc, TYPEC_CC_RD);
	if (port == TYPEC_PORT_SRC)
		return s2mu106_pd_set_cc(tcpc, cc);

	guard(mutex)(&tc->pd_lock);
	if (tc->pd_stopped)
		return 0;
	if (!tc->pd_ready)
		return -EBUSY;
	return s2mu106_pd_set_port(tc, S2MU106_PORT_DRP, S2MU106_PORT_RP_DEFAULT);
}

static int s2mu106_pd_set_polarity(struct tcpc_dev *tcpc, enum typec_cc_polarity polarity)
{
	struct s2mu106_typec *tc = s2mu106_pd_to_tc(tcpc);

	guard(mutex)(&tc->pd_lock);
	tc->polarity = polarity;
	return 0;
}

static int s2mu106_pd_set_vconn(struct tcpc_dev *tcpc, bool on)
{
	struct s2mu106_typec *tc = s2mu106_pd_to_tc(tcpc);
	u8 setting = S2MU106_VCONN_MANUAL;

	guard(mutex)(&tc->pd_lock);
	if (tc->pd_stopped)
		return 0;
	if (on) {
		if (!tc->pd_ready)
			return -EBUSY;
		setting |= tc->polarity == TYPEC_POLARITY_CC1 ?
			   S2MU106_VCONN_CC2 : S2MU106_VCONN_CC1;
	}
	return s2mu106_pd_update_bits(tc, S2MU106_REG_PLUG_CTRL_RPRD, S2MU106_RPRD_VCONN, setting);
}

static int s2mu106_pd_drive_vbus(struct s2mu106_typec *tc, bool on)
{
	int ret;

	if (tc->vbus_on == on)
		return 0;
	ret = on ? regulator_enable(tc->vbus) : regulator_disable(tc->vbus);
	if (ret)
		return ret;

	tc->vbus_on = on;
	if (on)
		pm_stay_awake(&tc->client->dev);
	else
		pm_relax(&tc->client->dev);
	return 0;
}

static int s2mu106_pd_set_vbus(struct tcpc_dev *tcpc, bool on, bool charge)
{
	struct s2mu106_typec *tc = s2mu106_pd_to_tc(tcpc);
	int ret;

	guard(mutex)(&tc->pd_lock);
	if (on && (tc->pd_stopped || !tc->pd_ready))
		return -EBUSY;
	ret = s2mu106_pd_drive_vbus(tc, on);
	if (!ret && tc->tcpm && !tc->pd_stopped)
		tcpm_vbus_change(tc->tcpm);
	return ret;
}

static int s2mu106_pd_set_rx(struct tcpc_dev *tcpc, bool on)
{
	struct s2mu106_typec *tc = s2mu106_pd_to_tc(tcpc);

	guard(mutex)(&tc->pd_lock);
	if (on && (tc->pd_stopped || !tc->pd_ready))
		return -EBUSY;
	/* The PHY consumes the messages. Gate delivery to TCPM in the IRQ. */
	tc->pd_rx = on;
	return 0;
}

static int s2mu106_pd_set_roles(struct tcpc_dev *tcpc, bool attached,
				enum typec_role power, enum typec_data_role data)
{
	struct s2mu106_typec *tc = s2mu106_pd_to_tc(tcpc);
	u8 val = 0;
	int ret;

	guard(mutex)(&tc->pd_lock);
	if (tc->pd_stopped)
		return 0;
	if (attached && !tc->pd_ready)
		return -EBUSY;
	if (power == TYPEC_SOURCE)
		val |= S2MU106_MSG_POWER_ROLE;
	if (data == TYPEC_HOST)
		val |= S2MU106_MSG_DATA_ROLE;
	ret = s2mu106_pd_update_bits(tc, S2MU106_REG_PLUG_CTRL_MSG,
				     S2MU106_MSG_DATA_ROLE | S2MU106_MSG_POWER_ROLE, val);
	if (!ret) {
		if (!attached || tc->pd_role != power)
			tc->pd_first_goodcrc = false;
		tc->pd_role = power;
	}
	return ret;
}

static int s2mu106_pd_reset(struct s2mu106_typec *tc)
{
	int ret;

	ret = i2c_smbus_write_byte_data(tc->client, S2MU106_REG_ETC, S2MU106_SELF_RESET);
	if (ret)
		return ret;
	return i2c_smbus_write_byte_data(tc->client, S2MU106_REG_ETC, 0);
}

static int s2mu106_pd_hard_reset(struct s2mu106_typec *tc)
{
	struct i2c_client *client = tc->client;
	u8 request = S2MU106_MSG_HARD_RESET | S2MU106_MSG_MANUAL;
	int ret, restore, saved;

	saved = i2c_smbus_read_byte_data(client, S2MU106_REG_PLUG_CTRL_PD12);
	if (saved < 0)
		return saved;
	ret = i2c_smbus_write_byte_data(client, S2MU106_REG_MSG_SEND_CON, request);
	if (ret)
		return ret;
	ret = i2c_smbus_write_byte_data(client, S2MU106_REG_MSG_SEND_CON,
					request | S2MU106_MSG_SEND);
	if (ret)
		return ret;
	usleep_range(200, 250);
	ret = i2c_smbus_write_byte_data(client, S2MU106_REG_PLUG_CTRL_PD12,
					(saved & ~S2MU106_PD12_MANUAL) | S2MU106_PD12_MANUAL_OFF);
	if (!ret)
		ret = i2c_smbus_write_byte_data(client, S2MU106_REG_MSG_SEND_CON,
						 S2MU106_MSG_MANUAL | S2MU106_MSG_HARD_EN);
	udelay(1);
	restore = i2c_smbus_write_byte_data(client, S2MU106_REG_MSG_SEND_CON, S2MU106_MSG_HARD_EN);
	usleep_range(3000, 3100);
	ret = ret ?: restore;
	restore = i2c_smbus_write_byte_data(client, S2MU106_REG_PLUG_CTRL_PD12, saved);
	ret = ret ?: restore;
	if (ret)
		return ret;
	return s2mu106_pd_reset(tc);
}

static int s2mu106_pd_transmit(struct tcpc_dev *tcpc, enum tcpm_transmit_type type,
			       const struct pd_message *msg, unsigned int negotiated_rev)
{
	struct s2mu106_typec *tc = s2mu106_pd_to_tc(tcpc);
	u8 wire[2 + PD_MAX_PAYLOAD * sizeof(__le32)];
	unsigned int count;
	int ret, restore;

	guard(mutex)(&tc->pd_lock);
	if (tc->pd_stopped || !tc->pd_ready)
		return -EBUSY;
	if (type == TCPC_TX_HARD_RESET) {
		ret = s2mu106_pd_hard_reset(tc);
		if (!ret && tc->tcpm)
			tcpm_pd_transmit_complete(tc->tcpm, TCPC_TX_SUCCESS);
		return ret;
	}
	if (type != TCPC_TX_SOP)
		return -EOPNOTSUPP;
	if (!msg)
		return -EINVAL;

	count = pd_header_cnt_le(msg->header) * sizeof(msg->payload[0]);
	memcpy(wire, &msg->header, sizeof(msg->header));
	memcpy(wire + sizeof(msg->header), msg->payload, count);
	ret = i2c_smbus_write_i2c_block_data(tc->client, S2MU106_REG_MSG_TX_HEADER,
					     count + sizeof(msg->header), wire);
	if (ret)
		return ret;
	ret = i2c_smbus_write_byte_data(tc->client, S2MU106_REG_MSG_SEND_CON,
					S2MU106_MSG_HARD_EN | S2MU106_MSG_MANUAL |
					S2MU106_MSG_SEND);
	restore = i2c_smbus_write_byte_data(tc->client, S2MU106_REG_MSG_SEND_CON,
					    S2MU106_MSG_HARD_EN | S2MU106_MSG_MANUAL);
	return ret ?: restore;
}

static int s2mu106_pd_init(struct tcpc_dev *tcpc)
{
	struct s2mu106_typec *tc = s2mu106_pd_to_tc(tcpc);

	guard(mutex)(&tc->pd_lock);
	tc->pd_rx = false;
	return s2mu106_pd_reset(tc);
}

static bool s2mu106_pd_cable_comm_capable(struct tcpc_dev *tcpc)
{
	return false;
}

static struct tcpm_port *s2mu106_pd_register(struct s2mu106_typec *tc,
					     struct fwnode_handle *connector)
{
	int ret;

	tc->tcpc = (struct tcpc_dev) {
		.fwnode = fwnode_handle_get(connector),
		.init = s2mu106_pd_init,
		.get_vbus = s2mu106_pd_get_vbus,
		.get_current_limit = s2mu106_pd_get_current_limit,
		.set_current_limit = s2mu106_pd_set_current_limit,
		.allow_pps_request = s2mu106_pd_allow_pps_request,
		.get_cc = s2mu106_pd_get_cc,
		.set_cc = s2mu106_pd_set_cc,
		.start_toggling = s2mu106_pd_start_toggling,
		.set_polarity = s2mu106_pd_set_polarity,
		.set_vconn = s2mu106_pd_set_vconn,
		.set_vbus = s2mu106_pd_set_vbus,
		.set_pd_rx = s2mu106_pd_set_rx,
		.set_roles = s2mu106_pd_set_roles,
		.pd_transmit = s2mu106_pd_transmit,
		.cable_comm_capable = s2mu106_pd_cable_comm_capable,
	};
	ret = s2mu106_pd_init(&tc->tcpc);
	if (ret)
		return ERR_PTR(ret);
	return tcpm_register_port(&tc->client->dev, &tc->tcpc);
}

/* Called with pd_lock held. */
static void s2mu106_pd_refresh(struct s2mu106_typec *tc)
{
	int status, cc = 0, vbus;
	bool was_ready = tc->pd_ready;
	bool attached;

	status = i2c_smbus_read_byte_data(tc->client, S2MU106_REG_PLUG_MON2);
	if (status < 0)
		goto fault;
	status = FIELD_GET(S2MU106_PLUG_POWER_ROLE, status);
	attached = status == S2MU106_ATTACHED_SOURCE || status == S2MU106_ATTACHED_SINK;
	if (attached) {
		cc = i2c_smbus_read_byte_data(tc->client, S2MU106_REG_PLUG_MON1);
		if (cc < 0 || FIELD_GET(S2MU106_CC1, cc) == S2MU106_CC_SHORT ||
		    FIELD_GET(S2MU106_CC2, cc) == S2MU106_CC_SHORT)
			goto fault;
		if (status == S2MU106_ATTACHED_SINK) {
			cc = i2c_smbus_read_byte_data(tc->client, S2MU106_REG_PLUG_FSM_MON);
			if (cc < 0)
				goto fault;
		}
	}
	vbus = s2mu106_pd_read_vbus(tc);
	if (vbus < 0)
		goto fault;
	tc->pd_ready = true;
	goto notify;

fault:
	tc->pd_ready = false;
	status = 0;
	cc = 0;
	vbus = 0;
	if (s2mu106_pd_drive_vbus(tc, false))
		dev_err_ratelimited(&tc->client->dev, "cannot isolate the connector\n");
	if (was_ready)
		s2mu106_pd_update_bits(tc, S2MU106_REG_PLUG_CTRL_RPRD, S2MU106_RPRD_VCONN,
					S2MU106_VCONN_MANUAL);
	tc->pd_rx = false;

notify:
	if (tc->tcpm) {
		if (was_ready != tc->pd_ready && tc->pd_ready)
			tcpm_port_error_recovery(tc->tcpm);
		if (tc->pd_status != status || tc->pd_cc != cc || was_ready != tc->pd_ready)
			tcpm_cc_change(tc->tcpm);
		if (tc->pd_vbus != vbus || was_ready != tc->pd_ready)
			tcpm_vbus_change(tc->tcpm);
	}
	tc->pd_status = status;
	tc->pd_cc = cc;
	tc->pd_vbus = vbus;
}

static void s2mu106_pd_receive(struct s2mu106_typec *tc)
{
	struct pd_message msg = {};
	unsigned int count, i;
	int ret;

	if (!tc->pd_ready || !tc->pd_rx)
		return;
	ret = i2c_smbus_read_i2c_block_data(tc->client, S2MU106_REG_MSG_RX_HEADER,
					    sizeof(msg.header), (u8 *)&msg.header);
	if (ret != sizeof(msg.header))
		return;
	count = pd_header_cnt_le(msg.header);
	for (i = 0; i < count; i++) {
		ret = i2c_smbus_read_i2c_block_data(tc->client,
						    S2MU106_REG_MSG_RX_PAYLOAD + i * sizeof(__le32),
						    sizeof(__le32), (u8 *)&msg.payload[i]);
		if (ret != sizeof(__le32))
			return;
	}
	tcpm_pd_receive(tc->tcpm, &msg, TCPC_TX_SOP);
}

static void s2mu106_pd_irq(struct s2mu106_typec *tc, const u8 *status)
{
	bool rx, goodcrc;

	if (tc->pd_stopped || !tc->tcpm)
		return;

	s2mu106_pd_refresh(tc);
	if (status[4] & S2MU106_INT4_DETACH) {
		tc->pd_first_goodcrc = false;
		if (tc->pd_status != S2MU106_ATTACHED_SOURCE && tc->vbus_on)
			s2mu106_pd_drive_vbus(tc, false);
	}
	if (status[5] & S2MU106_INT5_HARD_RESET) {
		tc->pd_first_goodcrc = false;
		tcpm_pd_hard_reset(tc->tcpm);
		return;
	}
	goodcrc = status[0] & S2MU106_INT0_GOODCRC;
	rx = (status[4] & S2MU106_INT4_MSG_PASS) && !(status[3] & S2MU106_INT3_UNS_CMD_DATA);
	/* The first source GoodCRC can assert MSG_PASS on its own. */
	if (goodcrc && tc->pd_role == TYPEC_SOURCE && !tc->pd_first_goodcrc) {
		tc->pd_first_goodcrc = true;
		rx = rx && (status[2] & S2MU106_INT2_REQUEST);
	}
	if (goodcrc)
		tcpm_pd_transmit_complete(tc->tcpm, TCPC_TX_SUCCESS);
	else if (status[4] & S2MU106_INT4_MSG_ERROR)
		tcpm_pd_transmit_complete(tc->tcpm, TCPC_TX_FAILED);
	if (rx)
		s2mu106_pd_receive(tc);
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

	if (tc->pd_enabled) {
		guard(mutex)(&tc->pd_lock);
		if (tc->pd_stopped)
			return;
		s2mu106_pd_refresh(tc);
		/* The charger supplies VBUS presence independently of CC IRQs. */
		if (tc->pd_status || tc->pd_vbus || tc->vbus_on)
			interval = msecs_to_jiffies(S2MU106_OTG_POLL_MS);
		queue_delayed_work(system_freezable_wq, &tc->poll, interval);
		return;
	}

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

	if (tc->pd_enabled) {
		guard(mutex)(&tc->pd_lock);
		if (s2mu106_typec_read_irqs(tc->client, status))
			return IRQ_NONE;
		s2mu106_pd_irq(tc, status);
		return memchr_inv(status, 0, sizeof(status)) ? IRQ_HANDLED : IRQ_NONE;
	}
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
	if (tc->pd_enabled) {
		masks[0] &= ~S2MU106_INT0_GOODCRC;
		masks[4] &= ~(S2MU106_INT4_MSG_PASS | S2MU106_INT4_MSG_ERROR);
		masks[5] &= ~S2MU106_INT5_HARD_RESET;
	}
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
	if (tc->port)
		typec_unregister_port(tc->port);
	usb_role_switch_put(tc->role_switch);
	fwnode_handle_put(tc->tcpc.fwnode);
}

static void s2mu106_pd_stop(struct s2mu106_typec *tc)
{
	struct i2c_client *client = tc->client;

	scoped_guard(mutex, &tc->pd_lock) {
		if (tc->pd_stopped)
			return;
		tc->pd_stopped = true;
		tc->pd_rx = false;
		if (s2mu106_pd_drive_vbus(tc, false))
			dev_err(&client->dev, "cannot disable PD source VBUS\n");
		if (tc->pd_restore) {
			i2c_smbus_write_byte_data(client, S2MU106_REG_PLUG_CTRL_MSG,
						   tc->pd_boot_msg);
			i2c_smbus_write_byte_data(client, S2MU106_REG_PLUG_CTRL_PD12,
						   tc->pd_boot_pd12);
		}
	}
	cancel_delayed_work_sync(&tc->poll);
}

static void s2mu106_pd_unregister(void *data)
{
	struct s2mu106_typec *tc = data;

	s2mu106_pd_stop(tc);
	tcpm_unregister_port(tc->tcpm);
	tc->tcpm = NULL;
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
	struct fwnode_handle *connector __free(fwnode_handle) = NULL;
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

	connector = device_get_named_child_node(dev, "connector");
	if (!connector)
		return dev_err_probe(dev, -ENODEV, "no connector node\n");
	cap.fwnode = connector;
	dual_role = fwnode_property_match_string(connector, "power-role", "dual") >= 0;
	tc->pd_enabled = dual_role && !s2mu106_charger_boot && client->irq > 0 &&
			 i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_I2C_BLOCK) &&
			 fwnode_property_present(connector, "sink-pdos") &&
			 !fwnode_property_read_bool(connector, "pd-disable");
	if (dual_role && !s2mu106_charger_boot) {
		tc->vbus = devm_regulator_get(dev, "vbus");
		if (IS_ERR(tc->vbus))
			return dev_err_probe(dev, PTR_ERR(tc->vbus), "cannot get OTG VBUS\n");
		if (!tc->pd_enabled) {
			tc->role_switch = fwnode_usb_role_switch_get(connector);
			if (IS_ERR(tc->role_switch))
				return dev_err_probe(dev, PTR_ERR(tc->role_switch),
						     "cannot get USB role switch\n");
			if (!tc->role_switch)
				return dev_err_probe(dev, -EPROBE_DEFER,
						     "USB role switch unavailable\n");
		}
		cap.type = TYPEC_PORT_DRP;
		cap.data = TYPEC_PORT_DRD;
	}

	if (tc->pd_enabled) {
		ret = devm_mutex_init(dev, &tc->pd_lock);
		if (ret)
			return ret;
		tc->charger = devm_power_supply_get_by_reference(dev, "power-supplies");
		if (IS_ERR(tc->charger))
			return dev_err_probe(dev, PTR_ERR(tc->charger),
					     "cannot get the VBUS monitor\n");
		if (!tc->charger)
			return dev_err_probe(dev, -EPROBE_DEFER, "VBUS monitor unavailable\n");
	} else {
		tc->port = typec_register_port(dev, &cap);
		if (IS_ERR(tc->port)) {
			usb_role_switch_put(tc->role_switch);
			return dev_err_probe(dev, PTR_ERR(tc->port), "cannot register port\n");
		}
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
	if (tc->pd_enabled) {
		struct tcpm_port *tcpm;

		ret = i2c_smbus_read_byte_data(client, S2MU106_REG_PLUG_CTRL_MSG);
		if (ret < 0)
			return dev_err_probe(dev, ret, "cannot save the PD role\n");
		tc->pd_boot_msg = ret;
		ret = i2c_smbus_read_byte_data(client, S2MU106_REG_PLUG_CTRL_PD12);
		if (ret < 0)
			return dev_err_probe(dev, ret, "cannot save the PD line configuration\n");
		tc->pd_boot_pd12 = ret;
		tc->pd_restore = true;
		scoped_guard(mutex, &tc->pd_lock)
			s2mu106_pd_refresh(tc);
		tcpm = s2mu106_pd_register(tc, connector);
		if (IS_ERR(tcpm)) {
			s2mu106_pd_stop(tc);
			return dev_err_probe(dev, PTR_ERR(tcpm), "cannot register the PD port\n");
		}
		scoped_guard(mutex, &tc->pd_lock)
			tc->tcpm = tcpm;
		ret = devm_add_action_or_reset(dev, s2mu106_pd_unregister, tc);
		if (ret)
			return ret;
	}
	ret = s2mu106_typec_init_irq(tc);
	if (ret)
		return dev_err_probe(dev, ret, "cannot configure connector IRQ\n");

	i2c_set_clientdata(client, tc);
	queue_delayed_work(system_freezable_wq, &tc->poll, 0);
	return 0;
}

static void s2mu106_typec_shutdown(struct i2c_client *client)
{
	struct s2mu106_typec *tc = i2c_get_clientdata(client);

	if (tc->restore_irq_masks)
		disable_irq(client->irq);
	if (tc->pd_enabled)
		s2mu106_pd_stop(tc);
	cancel_delayed_work_sync(&tc->poll);
	if (s2mu106_leave_source(tc))
		dev_err(&client->dev, "cannot stop USB host mode\n");
	s2mu106_restore_drp(tc);
	s2mu106_typec_restore_irqs(tc);
}

static int s2mu106_typec_prepare(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct s2mu106_typec *tc = i2c_get_clientdata(client);

	if (tc->restore_irq_masks)
		disable_irq(client->irq);
	return 0;
}

static void s2mu106_typec_complete(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct s2mu106_typec *tc = i2c_get_clientdata(client);

	if (tc->restore_irq_masks)
		enable_irq(client->irq);
}

static const struct dev_pm_ops s2mu106_typec_pm_ops = {
	.prepare = pm_sleep_ptr(s2mu106_typec_prepare),
	.complete = pm_sleep_ptr(s2mu106_typec_complete),
};

static const struct of_device_id s2mu106_typec_of_match[] = {
	{ .compatible = "samsung,s2mu106-typec" },
	{ }
};
MODULE_DEVICE_TABLE(of, s2mu106_typec_of_match);

static struct i2c_driver s2mu106_typec_driver = {
	.driver = {
		.name = "s2mu106-typec",
		.of_match_table = s2mu106_typec_of_match,
		.pm = pm_sleep_ptr(&s2mu106_typec_pm_ops),
	},
	.probe = s2mu106_typec_probe,
	.shutdown = s2mu106_typec_shutdown,
};
module_i2c_driver(s2mu106_typec_driver);

MODULE_DESCRIPTION("Samsung S2MU106 USB Type-C port driver");
MODULE_LICENSE("GPL");
