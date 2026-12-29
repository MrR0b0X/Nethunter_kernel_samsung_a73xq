// SPDX-License-Identifier: GPL-2.0-only
/*
 * The Type-C port of the Silicon Mitus SM5714 (charger, fuel gauge, USB
 * switch and a Type-C/PD block in one chip, found in the Samsung Galaxy
 * A13 SM-A137F).
 *
 * The bootloader leaves the port a sink only. This driver makes it dual
 * role (the chip toggles Rp and Rd by itself) and follows what the chip
 * finds on CC:
 *
 * - a source (a PC, a charger): the USB controller stays a device;
 * - a sink (an OTG adapter, a USB-C flash drive): VBUS out (a regulator:
 *   the charger's boost) and the USB controller a host;
 * - nothing, an audio or a debug accessory: VBUS off, a device.
 *
 * A device is the USB controller's default role too, so that a USB link to
 * a PC works whatever happens here. While VBUS goes out the phone stays
 * awake (a sleep would leave the devices on the port without their host).
 *
 * Connectors with PD capabilities use TCPM. The CC-only path also supports
 * boards that report attachment without switching roles or driving VBUS.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/mod_devicetable.h>
#include <linux/power_supply.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/pm_wakeirq.h>
#include <linux/pm_wakeup.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/usb/role.h>
#include <linux/usb/tcpm.h>
#include <linux/usb/typec.h>
#include <linux/workqueue.h>

/* interrupts (cleared by reading) and their masks (1: masked) */
#define SM5714_TC_INT1			0x01
#define SM5714_TC_INT_NUM		5
#define SM5714_TC_INT_MASK1		0x06
#define  SM5714_TC_INT1_VBUSPOK		BIT(0)
#define  SM5714_TC_INT1_ATTACH		BIT(3)
#define  SM5714_TC_INT1_DETACH		BIT(4)
#define  SM5714_TC_INT2_SRC_ADV_CHG	BIT(4)
#define  SM5714_TC_INT2_VBUS_0V		BIT(5)
#define  SM5714_TC_INT2_VCONN_DISCHG	BIT(2)
#define  SM5714_TC_INT3_VCONN_OCP	BIT(3)
#define  SM5714_TC_INT4_RX_DONE		BIT(0)
#define  SM5714_TC_INT4_TX_DONE		BIT(1)
#define  SM5714_TC_INT4_TX_ERR		BIT(2)
#define  SM5714_TC_INT4_HARD_RESET_RX	BIT(5)
#define  SM5714_TC_INT4_HARD_RESET_DONE	BIT(6)
#define  SM5714_TC_INT4_TX_DISCARD	BIT(7)
#define  SM5714_TC_INT5_CC_ABNORMAL	BIT(7)
#define SM5714_TC_STATUS1		0x0b
#define  SM5714_TC_STATUS1_VBUSPOK	BIT(0)
#define  SM5714_TC_STATUS1_ATTACH	BIT(3)
#define SM5714_TC_STATUS2		0x0c
#define  SM5714_TC_STATUS2_VBUS_0V	BIT(5)
#define SM5714_TC_STATUS3		0x0d
#define  SM5714_TC_STATUS3_WATER		BIT(0)
#define  SM5714_TC_STATUS3_CC_OVP	GENMASK(2, 1)
#define  SM5714_TC_INT3_WATER_RELEASE	BIT(4)
#define SM5714_TC_STATUS5		0x0f
#define  SM5714_TC_STATUS5_SBU_OVP	GENMASK(1, 0)
#define  SM5714_TC_STATUS5_CC_ABNORMAL	BIT(7)
#define SM5714_TC_STATUS3_FAULT		(SM5714_TC_STATUS3_WATER | SM5714_TC_STATUS3_CC_OVP)
#define SM5714_TC_ADC_CNTL1		0x19
#define  SM5714_TC_ADC_DONE		BIT(7)
#define  SM5714_TC_ADC_SBU1		0x09
#define  SM5714_TC_ADC_SBU2		0x0b
#define SM5714_TC_ADC_CNTL2		0x1a
#define SM5714_TC_CORR_CNTL4		0x23
#define SM5714_TC_CORR_CNTL5		0x24
#define SM5714_TC_CORR_CNTL6		0x25
#define SM5714_TC_SBU_OFF_THRESHOLD	0x24
#define SM5714_TC_SBU_ON_THRESHOLD	0x3e
#define SM5714_TC_CC_STATUS		0x28
/* what is on the other end */
#define  SM5714_TC_CC_ATTACH		GENMASK(2, 0)
#define   SM5714_TC_PARTNER_SOURCE	1
#define   SM5714_TC_PARTNER_SINK	2
#define   SM5714_TC_PARTNER_AUDIO	3
#define   SM5714_TC_PARTNER_DEBUG	4
#define   SM5714_TC_PARTNER_DEBUG_ORI	5
#define  SM5714_TC_CC_ADV_CURRENT	GENMASK(4, 3)
#define   SM5714_TC_CC_ADV_1_5A		1
/* the plug the other way round: CC2 */
#define  SM5714_TC_CC_FLIP		BIT(5)
#define  SM5714_TC_CC_POWERED_CABLE	BIT(6)
#define SM5714_TC_CC_CNTL1		0x29
/* 0: dual role, 1: sink only, 2: source only */
#define  SM5714_TC_CC_PORT		GENMASK(3, 2)
#define   SM5714_TC_PORT_DRP		0
#define   SM5714_TC_PORT_SNK		1
#define   SM5714_TC_PORT_SRC		2
#define  SM5714_TC_CC_NORMAL		BIT(6)
#define  SM5714_TC_CC_FORCE_MODE	BIT(0)
#define  SM5714_TC_CC_RP		GENMASK(5, 4)
#define SM5714_TC_CC_CNTL3		0x2b
#define  SM5714_TC_CC_MANUAL		BIT(7)
#define  SM5714_TC_CC_OPEN		BIT(3)
#define  SM5714_TC_CC_RD		BIT(1)
#define  SM5714_TC_CC_RP_DEFAULT	BIT(0)
#define  SM5714_TC_CC_HOLD		GENMASK(5, 4)
#define SM5714_TC_CC_CNTL5		0x2d
#define  SM5714_TC_VCONN_OFF		0x18
#define  SM5714_TC_VCONN_CC1		0x1a
#define  SM5714_TC_VCONN_CC2		0x19
#define SM5714_TC_CC_CNTL7		0x2f
#define  SM5714_TC_CC_SWAP		BIT(0)
#define SM5714_TC_PD_CNTL1		0x38
#define  SM5714_TC_PD_RX_EN		BIT(3)
#define SM5714_TC_PD_CNTL2		0x39
#define  SM5714_TC_PD_POWER_ROLE	BIT(1)
#define  SM5714_TC_PD_DATA_ROLE		BIT(0)
#define SM5714_TC_PD_CNTL4		0x3b
#define  SM5714_TC_PD_HARD_RESET	BIT(2)
#define  SM5714_TC_PD_PROTOCOL_RESET	BIT(0)
#define SM5714_TC_RX_SRC		0x41
#define  SM5714_TC_RX_SRC_MASK		GENMASK(3, 0)
#define SM5714_TC_RX_HEADER		0x42
#define SM5714_TC_RX_PAYLOAD		0x44
#define SM5714_TC_RX_BUF		0x5e
#define  SM5714_TC_RX_READ_DONE		BIT(7)
#define SM5714_TC_RX_BUF_ST		0x5f
#define  SM5714_TC_RX_FLUSH		BIT(4)
#define SM5714_TC_TX_HEADER		0x60
#define SM5714_TC_TX_PAYLOAD		0x62
#define SM5714_TC_TX_REQ		0x7e
#define  SM5714_TC_TX_SOP		0x07
#define  SM5714_TC_TX_SOP_PRIME		0x17
#define  SM5714_TC_TX_SOP_PRIME_PRIME	0x27
#define SM5714_TC_CORR_CNTL9		0x92
#define SM5714_TC_CORR_TH3		0xa4
#define SM5714_TC_CORR_TH6		0xa7
#define SM5714_TC_CORR_TH7		0xa8
#define SM5714_TC_CORR_OPT4		0xc8

/* the attach, detach and VBUS interrupts in the first status byte */
#define SM5714_TC_INT1_OPEN		(SM5714_TC_INT1_ATTACH | \
					 SM5714_TC_INT1_DETACH | \
					 SM5714_TC_INT1_VBUSPOK)

/* polling interval, also used to retry a failed update */
#define SM5714_TC_POLL			HZ

/*
 * Off: keep the port in sink mode without OTG:
 * sm5714.dual_role=0 on the command line, should a dual role port on the
 * other end (a PC's USB-C port) take the phone for a host
 */
static bool dual_role = true;
module_param(dual_role, bool, 0444);
MODULE_PARM_DESC(dual_role, "the port dual role, for USB OTG (default on)");

enum sm5714_tc_state {
	SM5714_TC_DETACHED,
	SM5714_TC_SINK,		/* the other end a source: we take power */
	SM5714_TC_SOURCE,	/* the other end a sink: VBUS out, a host */
	SM5714_TC_AUDIO,
	SM5714_TC_DEBUG,
};

enum sm5714_pd_swap {
	SM5714_PD_NO_SWAP,
	SM5714_PD_SOURCE_TO_SINK,
	SM5714_PD_SINK_TO_SOURCE,
};

static const char * const sm5714_tc_states[] = {
	[SM5714_TC_DETACHED] = "nothing",
	[SM5714_TC_SINK] = "a source (the phone a device)",
	[SM5714_TC_SOURCE] = "a sink (VBUS out, the phone a host)",
	[SM5714_TC_AUDIO] = "an audio accessory",
	[SM5714_TC_DEBUG] = "a debug accessory",
};

static const u8 sm5714_pd_registers[] = {
	SM5714_TC_CC_CNTL3, SM5714_TC_CC_CNTL5, SM5714_TC_CC_CNTL7,
	SM5714_TC_PD_CNTL1, SM5714_TC_PD_CNTL2,
};

struct sm5714_tc {
	struct device *dev;
	struct regmap *regmap;
	struct regulator *vbus;
	struct usb_role_switch *role_sw;
	struct typec_port *port;
	struct typec_partner *partner;
	struct power_supply *supply;
	struct power_supply *charger;
	struct tcpc_dev tcpc;
	struct tcpm_port *tcpm;
	enum sm5714_pd_swap swap;
	enum typec_cc_polarity polarity;
	unsigned int pd_cc;
	bool pd_vbus;
	bool pd_enabled;
	bool pd_rx;
	bool pd_vconn;
	bool pd_hard_reset;
	bool pd_ready;
	int health;
	/* Serialize IRQs, polling and shutdown. */
	struct mutex lock;
	struct delayed_work poll;
	bool polling;
	bool monitor_only;
	bool port_fault;
	bool boot_wet;
	bool boot_water_check;
	bool restore_sbu_bias;
	unsigned int saved_corr5;
	unsigned int saved_corr6;
	bool stopped;
	bool ready;
	enum typec_port_type port_type;
	enum sm5714_tc_state state;
	bool vbus_on;
	enum usb_role role;
	/* CC_CNTL1 as the bootloader left it, to give back */
	unsigned int boot_cc_cntl1;
	u8 boot_irq_masks[SM5714_TC_INT_NUM];
	u8 boot_pd_regs[ARRAY_SIZE(sm5714_pd_registers)];
	bool restore_irq_masks;
	bool restore_pd_regs;
};

static const struct regmap_config sm5714_tc_regmap = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xff,
};

static int sm5714_tc_get_property(struct power_supply *psy,
				  enum power_supply_property prop,
				  union power_supply_propval *value)
{
	struct sm5714_tc *tc = power_supply_get_drvdata(psy);

	if (prop != POWER_SUPPLY_PROP_HEALTH)
		return -EINVAL;
	value->intval = READ_ONCE(tc->health);
	return 0;
}

static const enum power_supply_property sm5714_tc_properties[] = {
	POWER_SUPPLY_PROP_HEALTH,
};

static const struct power_supply_desc sm5714_tc_supply_desc = {
	.name = "sm5714-usbc",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = sm5714_tc_properties,
	.num_properties = ARRAY_SIZE(sm5714_tc_properties),
	.get_property = sm5714_tc_get_property,
};

static void sm5714_tc_set_health(struct sm5714_tc *tc, int health)
{
	if (!tc->supply || health == tc->health)
		return;
	WRITE_ONCE(tc->health, health);
	power_supply_changed(tc->supply);
}

static int sm5714_tc_set_port_type(struct sm5714_tc *tc,
				   enum typec_port_type type)
{
	unsigned int mode;
	int ret;

	switch (type) {
	case TYPEC_PORT_DRP:
		mode = SM5714_TC_PORT_DRP;
		break;
	case TYPEC_PORT_SNK:
		mode = SM5714_TC_PORT_SNK;
		break;
	case TYPEC_PORT_SRC:
		mode = SM5714_TC_PORT_SRC;
		break;
	default:
		return -EINVAL;
	}

	ret = regmap_update_bits(tc->regmap, SM5714_TC_CC_CNTL1,
				 SM5714_TC_CC_PORT, FIELD_PREP(SM5714_TC_CC_PORT, mode));
	if (!ret)
		tc->port_type = type;
	return ret;
}

static int sm5714_tc_port_type_set(struct typec_port *port,
				   enum typec_port_type type)
{
	struct sm5714_tc *tc = typec_get_drvdata(port);
	unsigned int status;
	int ret;

	guard(mutex)(&tc->lock);
	if (tc->stopped)
		return -ENODEV;
	if (!tc->ready)
		return -EAGAIN;
	if (tc->state != SM5714_TC_DETACHED || tc->vbus_on || tc->port_fault)
		return -EBUSY;

	ret = regmap_read(tc->regmap, SM5714_TC_STATUS3, &status);
	if (ret)
		return ret;
	if (status & SM5714_TC_STATUS3_FAULT)
		return -EBUSY;

	ret = regmap_read(tc->regmap, SM5714_TC_STATUS5, &status);
	if (ret)
		return ret;
	if (status & SM5714_TC_STATUS5_SBU_OVP)
		return -EBUSY;

	ret = regmap_read(tc->regmap, SM5714_TC_STATUS1, &status);
	if (ret)
		return ret;
	if (status & SM5714_TC_STATUS1_ATTACH)
		return -EBUSY;

	return sm5714_tc_set_port_type(tc, type);
}

static const struct typec_operations sm5714_tc_typec_ops = {
	.port_type_set = sm5714_tc_port_type_set,
};

static int sm5714_tc_vbus(struct sm5714_tc *tc, bool on)
{
	int ret;

	if (on == tc->vbus_on)
		return 0;
	ret = on ? regulator_enable(tc->vbus) : regulator_disable(tc->vbus);
	if (ret) {
		dev_err_ratelimited(tc->dev, "cannot switch VBUS out %s (%d)\n",
				    on ? "on" : "off", ret);
		return ret;
	}
	tc->vbus_on = on;
	return 0;
}

static struct sm5714_tc *sm5714_pd_to_tc(struct tcpc_dev *tcpc)
{
	return container_of(tcpc, struct sm5714_tc, tcpc);
}

static int sm5714_pd_vbus_present(struct tcpc_dev *tcpc)
{
	struct sm5714_tc *tc = sm5714_pd_to_tc(tcpc);
	unsigned int status;
	int ret;

	guard(mutex)(&tc->lock);
	if (!tc->pd_ready || tc->stopped)
		return 0;
	ret = regmap_read(tc->regmap, SM5714_TC_STATUS1, &status);
	if (ret)
		return ret;

	/* VBUSPOK senses the partner's source, independently of our boost. */
	return tc->vbus_on || (status & SM5714_TC_STATUS1_VBUSPOK);
}

static int sm5714_pd_get_cc(struct tcpc_dev *tcpc, enum typec_cc_status *cc1,
			    enum typec_cc_status *cc2)
{
	struct sm5714_tc *tc = sm5714_pd_to_tc(tcpc);
	enum typec_cc_status active = TYPEC_CC_OPEN;
	enum typec_cc_status other = TYPEC_CC_OPEN;
	unsigned int cc, status, current_mode;
	int ret;

	guard(mutex)(&tc->lock);
	*cc1 = TYPEC_CC_OPEN;
	*cc2 = TYPEC_CC_OPEN;
	if (!tc->pd_ready || tc->stopped)
		return 0;
	ret = regmap_read(tc->regmap, SM5714_TC_STATUS1, &status);
	if (ret)
		return ret;
	if (!(status & SM5714_TC_STATUS1_ATTACH))
		return 0;
	ret = regmap_read(tc->regmap, SM5714_TC_CC_STATUS, &cc);
	if (ret)
		return ret;

	switch (FIELD_GET(SM5714_TC_CC_ATTACH, cc)) {
	case SM5714_TC_PARTNER_SOURCE:
		current_mode = FIELD_GET(SM5714_TC_CC_ADV_CURRENT, cc);
		active = TYPEC_CC_RP_DEF;
		if (current_mode == SM5714_TC_CC_ADV_1_5A)
			active = TYPEC_CC_RP_1_5;
		else if (current_mode > SM5714_TC_CC_ADV_1_5A)
			active = TYPEC_CC_RP_3_0;
		break;
	case SM5714_TC_PARTNER_SINK:
		active = TYPEC_CC_RD;
		if (cc & SM5714_TC_CC_POWERED_CABLE)
			other = TYPEC_CC_RA;
		break;
	case SM5714_TC_PARTNER_AUDIO:
		active = TYPEC_CC_RA;
		other = TYPEC_CC_RA;
		break;
	}

	*cc1 = cc & SM5714_TC_CC_FLIP ? other : active;
	*cc2 = cc & SM5714_TC_CC_FLIP ? active : other;
	return 0;
}

static int sm5714_pd_get_current_limit(struct tcpc_dev *tcpc)
{
	return 500;
}

static int sm5714_pd_hold_cc(struct sm5714_tc *tc, unsigned int mode)
{
	return regmap_update_bits(tc->regmap, SM5714_TC_CC_CNTL3,
				  SM5714_TC_CC_HOLD, FIELD_PREP(SM5714_TC_CC_HOLD, mode));
}

static int sm5714_pd_set_cc(struct tcpc_dev *tcpc, enum typec_cc_status cc)
{
	struct sm5714_tc *tc = sm5714_pd_to_tc(tcpc);
	unsigned int status, port_mode, manual_mode;
	int ret;

	guard(mutex)(&tc->lock);
	if (tc->stopped)
		return 0;
	if (cc == TYPEC_CC_OPEN) {
		tc->swap = SM5714_PD_NO_SWAP;
		return regmap_write(tc->regmap, SM5714_TC_CC_CNTL3,
				    SM5714_TC_CC_MANUAL | SM5714_TC_CC_OPEN);
	}
	if (!tc->pd_ready)
		return -EBUSY;
	ret = regmap_read(tc->regmap, SM5714_TC_CC_STATUS, &status);
	if (ret)
		return ret;
	status = FIELD_GET(SM5714_TC_CC_ATTACH, status);

	if (cc == TYPEC_CC_RD) {
		if (status == SM5714_TC_PARTNER_SOURCE)
			return 0;
		port_mode = SM5714_TC_PORT_SNK;
		manual_mode = SM5714_TC_CC_RD;
	} else if (cc == TYPEC_CC_RP_DEF || cc == TYPEC_CC_RP_1_5 || cc == TYPEC_CC_RP_3_0) {
		if (status == SM5714_TC_PARTNER_SINK)
			return regmap_clear_bits(tc->regmap, SM5714_TC_CC_CNTL1, SM5714_TC_CC_RP);
		port_mode = SM5714_TC_PORT_SRC;
		manual_mode = SM5714_TC_CC_RP_DEFAULT;
	} else {
		return -EOPNOTSUPP;
	}

	if ((port_mode == SM5714_TC_PORT_SNK && tc->swap == SM5714_PD_SOURCE_TO_SINK) ||
	    (port_mode == SM5714_TC_PORT_SRC && tc->swap == SM5714_PD_SINK_TO_SOURCE)) {
		if (tc->swap == SM5714_PD_SOURCE_TO_SINK) {
			ret = sm5714_pd_hold_cc(tc, 1);
			if (ret)
				return ret;
		}
		ret = regmap_read(tc->regmap, SM5714_TC_CC_CNTL7, &status);
		if (ret)
			return ret;
		return regmap_write(tc->regmap, SM5714_TC_CC_CNTL7, status ^ SM5714_TC_CC_SWAP);
	}

	ret = regmap_write(tc->regmap, SM5714_TC_CC_CNTL1,
			    SM5714_TC_CC_NORMAL | SM5714_TC_CC_FORCE_MODE |
			    FIELD_PREP(SM5714_TC_CC_PORT, port_mode));
	if (ret)
		return ret;
	return regmap_write(tc->regmap, SM5714_TC_CC_CNTL3,
			    SM5714_TC_CC_MANUAL | manual_mode);
}

static int sm5714_pd_start_toggling(struct tcpc_dev *tcpc, enum typec_port_type port,
				    enum typec_cc_status cc)
{
	struct sm5714_tc *tc = sm5714_pd_to_tc(tcpc);
	int ret;

	if (port == TYPEC_PORT_SRC)
		return sm5714_pd_set_cc(tcpc, cc);
	if (port == TYPEC_PORT_SNK)
		return sm5714_pd_set_cc(tcpc, TYPEC_CC_RD);

	guard(mutex)(&tc->lock);
	if (tc->stopped)
		return 0;
	if (!tc->pd_ready)
		return -EBUSY;
	tc->swap = SM5714_PD_NO_SWAP;
	ret = regmap_write(tc->regmap, SM5714_TC_CC_CNTL1, SM5714_TC_CC_NORMAL);
	if (ret)
		return ret;
	return regmap_write(tc->regmap, SM5714_TC_CC_CNTL3, SM5714_TC_CC_MANUAL);
}

static int sm5714_pd_set_polarity(struct tcpc_dev *tcpc, enum typec_cc_polarity polarity)
{
	struct sm5714_tc *tc = sm5714_pd_to_tc(tcpc);

	guard(mutex)(&tc->lock);
	tc->polarity = polarity;
	return 0;
}

static int sm5714_pd_set_vconn_locked(struct sm5714_tc *tc, bool on)
{
	unsigned int setting = SM5714_TC_VCONN_OFF;
	int ret;

	if (on) {
		if (!tc->pd_ready || tc->stopped)
			return -EBUSY;
		setting = tc->polarity == TYPEC_POLARITY_CC1 ?
			  SM5714_TC_VCONN_CC2 : SM5714_TC_VCONN_CC1;
	}
	ret = regmap_write(tc->regmap, SM5714_TC_CC_CNTL5, setting);
	if (!ret)
		tc->pd_vconn = on;
	return ret;
}

static int sm5714_pd_set_vconn(struct tcpc_dev *tcpc, bool on)
{
	struct sm5714_tc *tc = sm5714_pd_to_tc(tcpc);

	guard(mutex)(&tc->lock);
	if (tc->stopped)
		return 0;
	return sm5714_pd_set_vconn_locked(tc, on);
}

static int sm5714_pd_set_vbus(struct tcpc_dev *tcpc, bool on, bool charge)
{
	struct sm5714_tc *tc = sm5714_pd_to_tc(tcpc);
	int ret;

	guard(mutex)(&tc->lock);
	if (on && (!tc->pd_ready || tc->stopped))
		return -EBUSY;
	if (!on && tc->pd_ready && tc->swap == SM5714_PD_SOURCE_TO_SINK) {
		ret = sm5714_pd_hold_cc(tc, 2);
		if (ret)
			return ret;
	}
	ret = sm5714_tc_vbus(tc, on);
	if (ret)
		return ret;
	if (on) {
		tc->swap = SM5714_PD_NO_SWAP;
		pm_stay_awake(tc->dev);
	} else {
		pm_relax(tc->dev);
	}
	if (tc->tcpm && !tc->stopped)
		tcpm_vbus_change(tc->tcpm);
	return 0;
}

static int sm5714_pd_set_rx_locked(struct sm5714_tc *tc, bool on)
{
	int ret;

	ret = regmap_update_bits(tc->regmap, SM5714_TC_PD_CNTL1, SM5714_TC_PD_RX_EN,
				 on ? SM5714_TC_PD_RX_EN : 0);
	if (!ret)
		tc->pd_rx = on;
	return ret;
}

static int sm5714_pd_set_rx(struct tcpc_dev *tcpc, bool on)
{
	struct sm5714_tc *tc = sm5714_pd_to_tc(tcpc);

	guard(mutex)(&tc->lock);
	if (tc->stopped)
		return 0;
	if (on && !tc->pd_ready)
		return -EBUSY;
	return sm5714_pd_set_rx_locked(tc, on);
}

static int sm5714_pd_set_roles(struct tcpc_dev *tcpc, bool attached,
			       enum typec_role power, enum typec_data_role data)
{
	struct sm5714_tc *tc = sm5714_pd_to_tc(tcpc);
	unsigned int val = 0;

	guard(mutex)(&tc->lock);
	if (tc->stopped)
		return 0;
	if (attached && !tc->pd_ready)
		return -EBUSY;
	if (power == TYPEC_SOURCE)
		val |= SM5714_TC_PD_POWER_ROLE;
	if (data == TYPEC_HOST)
		val |= SM5714_TC_PD_DATA_ROLE;
	return regmap_update_bits(tc->regmap, SM5714_TC_PD_CNTL2,
				  SM5714_TC_PD_POWER_ROLE | SM5714_TC_PD_DATA_ROLE, val);
}

static void sm5714_pd_track_swap(struct sm5714_tc *tc, const struct pd_message *msg)
{
	unsigned int cc;
	u8 command;

	if (pd_header_cnt_le(msg->header))
		return;
	command = pd_header_type_le(msg->header);
	if (command == PD_CTRL_REJECT || command == PD_CTRL_WAIT) {
		tc->swap = SM5714_PD_NO_SWAP;
		return;
	}
	if (command != PD_CTRL_PR_SWAP)
		return;
	if (regmap_read(tc->regmap, SM5714_TC_CC_STATUS, &cc))
		return;
	switch (FIELD_GET(SM5714_TC_CC_ATTACH, cc)) {
	case SM5714_TC_PARTNER_SOURCE:
		tc->swap = SM5714_PD_SINK_TO_SOURCE;
		break;
	case SM5714_TC_PARTNER_SINK:
		tc->swap = SM5714_PD_SOURCE_TO_SINK;
		break;
	}
}

static int sm5714_pd_transmit(struct tcpc_dev *tcpc, enum tcpm_transmit_type type,
			      const struct pd_message *msg, unsigned int negotiated_rev)
{
	struct sm5714_tc *tc = sm5714_pd_to_tc(tcpc);
	unsigned int count, request;
	int ret;

	guard(mutex)(&tc->lock);
	if (tc->stopped || !tc->pd_ready)
		return -EBUSY;
	if (type == TCPC_TX_HARD_RESET) {
		ret = regmap_set_bits(tc->regmap, SM5714_TC_PD_CNTL4, SM5714_TC_PD_HARD_RESET);
		if (!ret)
			tc->pd_hard_reset = true;
		return ret;
	}
	if (!msg)
		return -EINVAL;
	count = pd_header_cnt_le(msg->header);
	switch (type) {
	case TCPC_TX_SOP:
		request = SM5714_TC_TX_SOP;
		break;
	case TCPC_TX_SOP_PRIME:
		request = SM5714_TC_TX_SOP_PRIME;
		break;
	case TCPC_TX_SOP_PRIME_PRIME:
		request = SM5714_TC_TX_SOP_PRIME_PRIME;
		break;
	default:
		return -EOPNOTSUPP;
	}

	ret = regmap_bulk_write(tc->regmap, SM5714_TC_TX_HEADER, &msg->header, sizeof(msg->header));
	if (ret)
		return ret;
	if (count) {
		ret = regmap_bulk_write(tc->regmap, SM5714_TC_TX_PAYLOAD, msg->payload,
					count * sizeof(msg->payload[0]));
		if (ret)
			return ret;
	}
	ret = regmap_write(tc->regmap, SM5714_TC_TX_REQ, request);
	if (!ret && type == TCPC_TX_SOP)
		sm5714_pd_track_swap(tc, msg);
	return ret;
}

static int sm5714_pd_init(struct tcpc_dev *tcpc)
{
	struct sm5714_tc *tc = sm5714_pd_to_tc(tcpc);
	int ret;

	guard(mutex)(&tc->lock);
	ret = sm5714_pd_set_rx_locked(tc, false);
	if (ret)
		return ret;
	ret = regmap_write(tc->regmap, SM5714_TC_RX_BUF_ST, SM5714_TC_RX_FLUSH);
	if (ret)
		return ret;
	return regmap_write(tc->regmap, SM5714_TC_PD_CNTL4, SM5714_TC_PD_PROTOCOL_RESET);
}

static int sm5714_pd_set_current_limit(struct tcpc_dev *tcpc, u32 max_ma, u32 mv)
{
	struct sm5714_tc *tc = sm5714_pd_to_tc(tcpc);
	union power_supply_propval value = { .intval = max_ma * 1000 };

	return power_supply_set_property(tc->charger, POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
					 &value);
}

static bool sm5714_pd_allow_pps_request(struct tcpc_dev *tcpc, u32 mv, u32 ma)
{
	struct sm5714_tc *tc = sm5714_pd_to_tc(tcpc);
	union power_supply_propval value;

	if (mv <= 5200 && ma <= 500)
		return true;

	return tc->charger &&
	       !power_supply_get_property(tc->charger, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
					   &value) &&
	       value.intval == POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE;
}

static struct tcpm_port *sm5714_pd_register(struct sm5714_tc *tc, struct fwnode_handle *connector)
{
	int ret;

	tc->tcpc = (struct tcpc_dev) {
		.fwnode = fwnode_handle_get(connector),
		.init = sm5714_pd_init,
		.get_vbus = sm5714_pd_vbus_present,
		.get_current_limit = sm5714_pd_get_current_limit,
		.allow_pps_request = sm5714_pd_allow_pps_request,
		.get_cc = sm5714_pd_get_cc,
		.set_cc = sm5714_pd_set_cc,
		.start_toggling = sm5714_pd_start_toggling,
		.set_polarity = sm5714_pd_set_polarity,
		.set_vconn = sm5714_pd_set_vconn,
		.set_vbus = sm5714_pd_set_vbus,
		.set_pd_rx = sm5714_pd_set_rx,
		.set_roles = sm5714_pd_set_roles,
		.pd_transmit = sm5714_pd_transmit,
	};
	if (tc->charger)
		tc->tcpc.set_current_limit = sm5714_pd_set_current_limit;

	ret = sm5714_pd_init(&tc->tcpc);
	if (ret)
		return ERR_PTR(ret);
	return tcpm_register_port(tc->dev, &tc->tcpc);
}

static void sm5714_pd_receive(struct sm5714_tc *tc)
{
	struct pd_message msg = {};
	unsigned int count, origin;
	int ret = -EINVAL, ack;

	if (!tc->pd_ready || !tc->pd_rx)
		goto acknowledge;
	ret = regmap_bulk_read(tc->regmap, SM5714_TC_RX_HEADER, &msg.header, sizeof(msg.header));
	if (ret)
		goto acknowledge;
	count = pd_header_cnt_le(msg.header);
	if (count) {
		ret = regmap_bulk_read(tc->regmap, SM5714_TC_RX_PAYLOAD, msg.payload,
				       count * sizeof(msg.payload[0]));
		if (ret)
			goto acknowledge;
	}
	ret = regmap_read(tc->regmap, SM5714_TC_RX_SRC, &origin);

acknowledge:
	ack = regmap_write(tc->regmap, SM5714_TC_RX_BUF, SM5714_TC_RX_READ_DONE);
	if (ret || ack)
		return;

	origin = FIELD_GET(SM5714_TC_RX_SRC_MASK, origin);
	if (origin > TCPC_TX_SOP_PRIME_PRIME)
		return;
	if (origin == TCPC_TX_SOP) {
		sm5714_pd_track_swap(tc, &msg);
		if (tc->swap == SM5714_PD_SOURCE_TO_SINK && !count &&
		    pd_header_type_le(msg.header) == PD_CTRL_PS_RDY) {
			if (sm5714_pd_hold_cc(tc, 0))
				return;
			tc->swap = SM5714_PD_NO_SWAP;
		}
	}
	tcpm_pd_receive(tc->tcpm, &msg, origin);
}

static void sm5714_pd_irq(struct sm5714_tc *tc, const u8 *ints)
{
	u8 status = ints[3];

	if ((ints[1] & SM5714_TC_INT2_VCONN_DISCHG) ||
	    (ints[2] & SM5714_TC_INT3_VCONN_OCP))
		sm5714_pd_set_vconn_locked(tc, false);
	if (ints[0] & SM5714_TC_INT1_DETACH)
		tc->swap = SM5714_PD_NO_SWAP;
	if (status & SM5714_TC_INT4_HARD_RESET_RX) {
		tc->swap = SM5714_PD_NO_SWAP;
		tcpm_pd_hard_reset(tc->tcpm);
	}
	if (status & SM5714_TC_INT4_RX_DONE)
		sm5714_pd_receive(tc);
	if (status & SM5714_TC_INT4_TX_DISCARD) {
		tc->pd_hard_reset = false;
		tcpm_pd_transmit_complete(tc->tcpm, TCPC_TX_DISCARDED);
	} else if (status & SM5714_TC_INT4_TX_ERR) {
		tc->pd_hard_reset = false;
		tcpm_pd_transmit_complete(tc->tcpm, TCPC_TX_FAILED);
	} else if ((status & SM5714_TC_INT4_TX_DONE) ||
		   ((status & SM5714_TC_INT4_HARD_RESET_DONE) && tc->pd_hard_reset)) {
		tc->pd_hard_reset = false;
		tcpm_pd_transmit_complete(tc->tcpm, TCPC_TX_SUCCESS);
	}
}

static int sm5714_tc_role(struct sm5714_tc *tc, enum usb_role role)
{
	int ret;

	if (role == tc->role)
		return 0;
	ret = usb_role_switch_set_role(tc->role_sw, role);
	if (ret) {
		dev_err_ratelimited(tc->dev, "cannot make the USB controller %s (%d)\n",
				    usb_role_string(role), ret);
		return ret;
	}
	tc->role = role;
	return 0;
}

/* the port's state for user space (/sys/class/typec) */
static void sm5714_tc_partner(struct sm5714_tc *tc, enum sm5714_tc_state st,
			      unsigned int cc)
{
	struct typec_partner_desc desc = {};

	if (tc->partner) {
		typec_unregister_partner(tc->partner);
		tc->partner = NULL;
	}
	typec_set_orientation(tc->port, st == SM5714_TC_DETACHED ?
			      TYPEC_ORIENTATION_NONE :
			      cc & SM5714_TC_CC_FLIP ?
			      TYPEC_ORIENTATION_REVERSE :
			      TYPEC_ORIENTATION_NORMAL);
	typec_set_pwr_role(tc->port, st == SM5714_TC_SOURCE ? TYPEC_SOURCE :
							    TYPEC_SINK);
	typec_set_data_role(tc->port, st == SM5714_TC_SOURCE ? TYPEC_HOST :
							     TYPEC_DEVICE);
	if (st == SM5714_TC_DETACHED)
		return;

	if (st == SM5714_TC_AUDIO)
		desc.accessory = TYPEC_ACCESSORY_AUDIO;
	else if (st == SM5714_TC_DEBUG)
		desc.accessory = TYPEC_ACCESSORY_DEBUG;
	tc->partner = typec_register_partner(tc->port, &desc);
	if (IS_ERR(tc->partner)) {
		dev_warn(tc->dev, "cannot register the partner (%ld)\n",
			 PTR_ERR(tc->partner));
		tc->partner = NULL;
	}
}

static enum sm5714_tc_state sm5714_tc_state_of(unsigned int st1,
					       unsigned int cc)
{
	if (!(st1 & SM5714_TC_STATUS1_ATTACH))
		return SM5714_TC_DETACHED;

	switch (FIELD_GET(SM5714_TC_CC_ATTACH, cc)) {
	case SM5714_TC_PARTNER_SOURCE:
		return SM5714_TC_SINK;
	case SM5714_TC_PARTNER_SINK:
		return SM5714_TC_SOURCE;
	case SM5714_TC_PARTNER_AUDIO:
		return SM5714_TC_AUDIO;
	case SM5714_TC_PARTNER_DEBUG:
	case SM5714_TC_PARTNER_DEBUG_ORI:
		return SM5714_TC_DEBUG;
	default:
		return SM5714_TC_DETACHED;
	}
}

static void sm5714_tc_update_pwr_opmode(struct sm5714_tc *tc,
				       enum sm5714_tc_state st, unsigned int cc,
				       unsigned int status5)
{
	enum typec_pwr_opmode mode = TYPEC_PWR_MODE_USB;
	unsigned int current_mode;

	if (st == SM5714_TC_SINK && !(status5 & SM5714_TC_STATUS5_CC_ABNORMAL)) {
		current_mode = FIELD_GET(SM5714_TC_CC_ADV_CURRENT, cc);
		if (current_mode == SM5714_TC_CC_ADV_1_5A)
			mode = TYPEC_PWR_MODE_1_5A;
		else if (current_mode > SM5714_TC_CC_ADV_1_5A)
			mode = TYPEC_PWR_MODE_3_0A;
	}
	typec_set_pwr_opmode(tc->port, mode);
}

static int sm5714_tc_read_adc(struct sm5714_tc *tc, unsigned int channel,
			      unsigned int *value)
{
	unsigned int status;
	int ret;

	ret = regmap_write(tc->regmap, SM5714_TC_ADC_CNTL1, channel);
	if (ret)
		return ret;
	ret = regmap_read_poll_timeout(tc->regmap, SM5714_TC_ADC_CNTL1, status,
				       status & SM5714_TC_ADC_DONE, 1000, 10000);
	if (ret)
		return ret;

	return regmap_read(tc->regmap, SM5714_TC_ADC_CNTL2, value);
}

static int sm5714_tc_read_sbu(struct sm5714_tc *tc, unsigned int *sbu1,
			      unsigned int *sbu2)
{
	int ret;

	ret = sm5714_tc_read_adc(tc, SM5714_TC_ADC_SBU1, sbu1);
	if (ret)
		return ret;

	return sm5714_tc_read_adc(tc, SM5714_TC_ADC_SBU2, sbu2);
}

static int sm5714_tc_restore_sbu_bias(struct sm5714_tc *tc)
{
	int ret, restore6;

	if (!tc->restore_sbu_bias)
		return 0;

	ret = regmap_write(tc->regmap, SM5714_TC_CORR_CNTL5, tc->saved_corr5);
	restore6 = regmap_write(tc->regmap, SM5714_TC_CORR_CNTL6, tc->saved_corr6);
	if (!ret && !restore6)
		tc->restore_sbu_bias = false;

	return ret ?: restore6;
}

static int sm5714_tc_read_sbu_biased(struct sm5714_tc *tc, unsigned int *sbu1,
				     unsigned int *sbu2)
{
	int ret, restore;

	ret = regmap_read(tc->regmap, SM5714_TC_CORR_CNTL5, &tc->saved_corr5);
	if (ret)
		return ret;
	ret = regmap_read(tc->regmap, SM5714_TC_CORR_CNTL6, &tc->saved_corr6);
	if (ret)
		return ret;

	tc->restore_sbu_bias = true;
	ret = regmap_write(tc->regmap, SM5714_TC_CORR_CNTL5, 0x98);
	if (!ret)
		ret = regmap_write(tc->regmap, SM5714_TC_CORR_CNTL6, 0x40);
	if (!ret) {
		usleep_range(5000, 5100);
		ret = sm5714_tc_read_sbu(tc, sbu1, sbu2);
	}

	restore = sm5714_tc_restore_sbu_bias(tc);
	return ret ?: restore;
}

/* A single sample of Samsung's boot-time SBU moisture check. */
static int sm5714_tc_sbu_wet(struct sm5714_tc *tc)
{
	unsigned int sbu1, sbu2, biased1, biased2;
	int ret;

	ret = sm5714_tc_read_sbu(tc, &sbu1, &sbu2);
	if (ret)
		return ret;
	if (min(sbu1, sbu2) > SM5714_TC_SBU_OFF_THRESHOLD)
		return 1;
	if (max(sbu1, sbu2) <= SM5714_TC_SBU_ON_THRESHOLD)
		return 0;

	ret = sm5714_tc_read_sbu_biased(tc, &biased1, &biased2);
	if (ret)
		return ret;

	return min(sbu1, sbu2) >= 2 || max(biased1, biased2) <= SM5714_TC_SBU_ON_THRESHOLD;
}

static int sm5714_tc_enable_water_detection(struct sm5714_tc *tc)
{
	static const struct reg_sequence setup[] = {
		{ SM5714_TC_CORR_CNTL5, 0x00 },
		{ 0xef, 0x20 },	/* Samsung's water detector setup register */
		{ SM5714_TC_CORR_CNTL4, 0x03 },
		{ SM5714_TC_CORR_OPT4, 0x7b },	/* Allow Rp detection when wet */
		{ SM5714_TC_CORR_CNTL9, 0x10 },
		{ SM5714_TC_CORR_TH3, 0x29 },	/* CC detection at 1 MOhm */
		{ SM5714_TC_CORR_TH7, 0x29 },	/* SBU detection at 1 MOhm */
		{ SM5714_TC_CORR_TH6, 0x13 },	/* Release at 1.2 MOhm */
	};
	struct reg_sequence saved[ARRAY_SIZE(setup)] = {};
	int ret, i;

	for (i = 0; i < ARRAY_SIZE(setup); i++) {
		saved[i].reg = setup[i].reg;
		ret = regmap_read(tc->regmap, saved[i].reg, &saved[i].def);
		if (ret)
			return ret;
	}

	ret = regmap_multi_reg_write(tc->regmap, setup, ARRAY_SIZE(setup));
	if (ret) {
		/* Restore the old comparator configuration after a partial write. */
		for (i = ARRAY_SIZE(saved) - 1; i >= 0; i--)
			if (regmap_write(tc->regmap, saved[i].reg, saved[i].def))
				dev_err(tc->dev, "cannot restore water detector register %#x\n", saved[i].reg);
	}
	return ret;
}

static int sm5714_tc_check_boot_water(struct sm5714_tc *tc)
{
	unsigned int status2, status3, adc_control;
	int ret, restore, sample;

	ret = regmap_read(tc->regmap, SM5714_TC_STATUS2, &status2);
	if (ret)
		return ret;
	ret = regmap_read(tc->regmap, SM5714_TC_STATUS3, &status3);
	if (ret)
		return ret;
	if (status2 & SM5714_TC_STATUS2_VBUS_0V || status3 & SM5714_TC_STATUS3_FAULT)
		return 0;

	ret = regmap_read(tc->regmap, SM5714_TC_ADC_CNTL1, &adc_control);
	if (ret)
		return ret;

	for (sample = 0; sample < 3; sample++) {
		if (sample)
			msleep(100);
		ret = sm5714_tc_sbu_wet(tc);
		if (ret <= 0)
			break;
	}
	restore = regmap_write(tc->regmap, SM5714_TC_ADC_CNTL1,
			       adc_control & ~SM5714_TC_ADC_DONE);
	if (ret < 0)
		return ret;

	return restore ?: ret;
}

/* Called with tc->lock held. The USB role itself is owned by TCPM. */
static int sm5714_pd_update(struct sm5714_tc *tc, bool ready, unsigned int cc,
			    bool vbus)
{
	bool was_ready = tc->pd_ready;
	int ret = 0, err;

	tc->pd_ready = ready;
	if (!ready) {
		err = sm5714_tc_vbus(tc, false);
		if (!err)
			pm_relax(tc->dev);
		ret = err;
		if (tc->pd_rx) {
			err = sm5714_pd_set_rx_locked(tc, false);
			ret = ret ?: err;
		}
		if (was_ready || tc->pd_vconn) {
			err = sm5714_pd_set_vconn_locked(tc, false);
			ret = ret ?: err;
		}
		tc->swap = SM5714_PD_NO_SWAP;
		cc = 0;
		vbus = false;
	}

	if (tc->tcpm) {
		if (was_ready != ready && ready)
			tcpm_port_error_recovery(tc->tcpm);
		if (tc->pd_cc != cc || was_ready != ready)
			tcpm_cc_change(tc->tcpm);
		if (tc->pd_vbus != vbus || was_ready != ready)
			tcpm_vbus_change(tc->tcpm);
	}
	tc->pd_cc = cc;
	tc->pd_vbus = vbus;
	return ret;
}

/* Called with tc->lock held. */
static int sm5714_tc_update(struct sm5714_tc *tc)
{
	enum sm5714_tc_state st = SM5714_TC_DETACHED;
	unsigned int st1 = 0, st2, st3, st5 = 0, cc = 0;
	int ret, vbus_ret;

	ret = sm5714_tc_restore_sbu_bias(tc);
	if (ret)
		goto unknown;
	if (tc->boot_water_check) {
		ret = sm5714_tc_check_boot_water(tc);
		if (ret < 0)
			goto unknown;
		tc->boot_water_check = false;
		tc->boot_wet = ret > 0;
	}

	ret = regmap_read(tc->regmap, SM5714_TC_STATUS3, &st3);
	if (ret)
		goto unknown;
	if (tc->boot_wet && !(st3 & SM5714_TC_STATUS3_FAULT)) {
		ret = regmap_read(tc->regmap, SM5714_TC_STATUS2, &st2);
		if (ret)
			goto unknown;
		if (st2 & SM5714_TC_STATUS2_VBUS_0V)
			tc->boot_wet = false;
	}
	if (!(st3 & SM5714_TC_STATUS3_FAULT)) {
		ret = regmap_read(tc->regmap, SM5714_TC_STATUS5, &st5);
		if (ret)
			goto unknown;
	}
	tc->port_fault = tc->boot_wet || (st3 & SM5714_TC_STATUS3_FAULT) ||
			 (st5 & SM5714_TC_STATUS5_SBU_OVP);
	if ((st3 & SM5714_TC_STATUS3_CC_OVP) || (st5 & SM5714_TC_STATUS5_SBU_OVP))
		sm5714_tc_set_health(tc, POWER_SUPPLY_HEALTH_OVERVOLTAGE);
	else if (tc->port_fault)
		sm5714_tc_set_health(tc, POWER_SUPPLY_HEALTH_UNSPEC_FAILURE);
	else
		sm5714_tc_set_health(tc, POWER_SUPPLY_HEALTH_GOOD);

	if (!tc->port_fault) {
		ret = regmap_read(tc->regmap, SM5714_TC_STATUS1, &st1);
		if (ret)
			goto unknown;
		if (st1 & SM5714_TC_STATUS1_ATTACH) {
			ret = regmap_read(tc->regmap, SM5714_TC_CC_STATUS, &cc);
			if (ret)
				goto unknown;
			st = sm5714_tc_state_of(st1, cc);
		}
	}

	if (tc->pd_enabled)
		return sm5714_pd_update(tc, !tc->port_fault &&
					!(st5 & SM5714_TC_STATUS5_CC_ABNORMAL), cc,
					tc->vbus_on || (st1 & SM5714_TC_STATUS1_VBUSPOK));

	if (st == SM5714_TC_SOURCE && tc->port_type == TYPEC_PORT_SNK)
		st = SM5714_TC_DETACHED;
	if (tc->monitor_only)
		goto report;

	if (st != SM5714_TC_SOURCE) {
		/* Cut VBUS before changing the USB role on a connector fault. */
		vbus_ret = tc->port_fault ? sm5714_tc_vbus(tc, false) : 0;
		ret = sm5714_tc_role(tc, USB_ROLE_DEVICE);
		if (!tc->port_fault)
			vbus_ret = sm5714_tc_vbus(tc, false);
		if (!ret)
			ret = vbus_ret;
	} else {
		/* An externally powered hub may already be supplying VBUS. */
		if (!(st1 & SM5714_TC_STATUS1_VBUSPOK)) {
			ret = sm5714_tc_vbus(tc, true);
			if (ret)
				return ret;
		}
		ret = sm5714_tc_role(tc, USB_ROLE_HOST);
		if (ret)
			sm5714_tc_vbus(tc, false);
	}

	if (tc->vbus_on || tc->role == USB_ROLE_HOST)
		pm_stay_awake(tc->dev);
	else
		pm_relax(tc->dev);
	if (ret)
		return ret;

report:
	if (st != tc->state) {
		dev_info(tc->dev, "CC: %s (STATUS1 %02x, CC_STATUS %02x)\n",
			 sm5714_tc_states[st], st1, cc);
		sm5714_tc_partner(tc, st, cc);
		tc->state = st;
	}
	sm5714_tc_update_pwr_opmode(tc, st, cc, st5);
	return 0;

unknown:
	if (tc->pd_enabled)
		sm5714_pd_update(tc, false, 0, false);
	if (!tc->monitor_only && tc->supply && tc->role == USB_ROLE_HOST) {
		sm5714_tc_vbus(tc, false);
		sm5714_tc_role(tc, USB_ROLE_DEVICE);
		if (!tc->vbus_on && tc->role != USB_ROLE_HOST)
			pm_relax(tc->dev);
	}
	if (tc->boot_wet)
		sm5714_tc_set_health(tc, POWER_SUPPLY_HEALTH_UNSPEC_FAILURE);
	else if (!tc->port_fault)
		sm5714_tc_set_health(tc, POWER_SUPPLY_HEALTH_UNKNOWN);
	return ret;
}

static void sm5714_tc_update_and_queue(struct sm5714_tc *tc)
{
	int ret;

	ret = sm5714_tc_update(tc);
	if (ret || tc->polling || tc->port_fault || tc->pd_enabled)
		queue_delayed_work(system_freezable_wq, &tc->poll, SM5714_TC_POLL);
}

/* the interrupts cleared: whether any was raised */
static bool sm5714_tc_read_ints(struct sm5714_tc *tc, u8 *ints)
{
	return !regmap_bulk_read(tc->regmap, SM5714_TC_INT1, ints, SM5714_TC_INT_NUM);
}

/*
 * None raised: not this chip's (or a line held low otherwise), told so,
 * so that a stuck line ends up disabled rather than looked at forever
 */
static irqreturn_t sm5714_tc_irq(int irq, void *data)
{
	struct sm5714_tc *tc = data;
	u8 ints[SM5714_TC_INT_NUM];
	bool have_ints;

	guard(mutex)(&tc->lock);
	have_ints = sm5714_tc_read_ints(tc, ints);
	if (!tc->stopped) {
		sm5714_tc_update_and_queue(tc);
		if (have_ints && tc->tcpm) {
			if (ints[0] & (SM5714_TC_INT1_ATTACH | SM5714_TC_INT1_DETACH) ||
			    ints[1] & SM5714_TC_INT2_SRC_ADV_CHG)
				tcpm_cc_change(tc->tcpm);
			if (ints[0] & SM5714_TC_INT1_VBUSPOK || ints[1] & SM5714_TC_INT2_VBUS_0V)
				tcpm_vbus_change(tc->tcpm);
			sm5714_pd_irq(tc, ints);
		}
	}
	return have_ints && memchr_inv(ints, 0, sizeof(ints)) ? IRQ_HANDLED : IRQ_NONE;
}

static void sm5714_tc_poll(struct work_struct *work)
{
	struct sm5714_tc *tc = container_of(work, struct sm5714_tc, poll.work);

	guard(mutex)(&tc->lock);
	if (!tc->stopped)
		sm5714_tc_update_and_queue(tc);
}

/*
 * Going away (or the phone going down): VBUS off, a device, the port a
 * sink only as the bootloader left it, the interrupts masked
 */
static void sm5714_tc_stop(struct sm5714_tc *tc)
{
	u8 masks[SM5714_TC_INT_NUM];
	int i;

	memset(masks, 0xff, sizeof(masks));
	scoped_guard(mutex, &tc->lock) {
		if (tc->stopped)
			return;
		tc->stopped = true;
		tc->pd_ready = false;
		sm5714_tc_restore_sbu_bias(tc);
		if (tc->restore_irq_masks)
			regmap_bulk_write(tc->regmap, SM5714_TC_INT_MASK1,
					  tc->boot_irq_masks, sizeof(tc->boot_irq_masks));
		if (!tc->monitor_only) {
			if (!tc->pd_enabled)
				sm5714_tc_role(tc, USB_ROLE_DEVICE);
			sm5714_tc_vbus(tc, false);
			pm_relax(tc->dev);
			tc->state = SM5714_TC_DETACHED;
			if (!tc->restore_irq_masks)
				regmap_bulk_write(tc->regmap, SM5714_TC_INT_MASK1, masks, sizeof(masks));
			regmap_write(tc->regmap, SM5714_TC_CC_CNTL1, tc->boot_cc_cntl1);
		}
		if (tc->restore_pd_regs) {
			for (i = 0; i < ARRAY_SIZE(sm5714_pd_registers); i++)
				regmap_write(tc->regmap, sm5714_pd_registers[i],
					     tc->boot_pd_regs[i]);
		}
	}
	cancel_delayed_work_sync(&tc->poll);
}

static void sm5714_tc_remove_action(void *data)
{
	struct sm5714_tc *tc = data;

	sm5714_tc_stop(tc);
	if (tc->partner)
		typec_unregister_partner(tc->partner);
	if (tc->port)
		typec_unregister_port(tc->port);
	usb_role_switch_put(tc->role_sw);
	fwnode_handle_put(tc->tcpc.fwnode);
}

static void sm5714_pd_remove_action(void *data)
{
	struct sm5714_tc *tc = data;

	sm5714_tc_stop(tc);
	tcpm_unregister_port(tc->tcpm);
	tc->tcpm = NULL;
}

static int sm5714_tc_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config supply_config = {};
	struct typec_capability cap = {};
	struct fwnode_handle *connector __free(fwnode_handle) = NULL;
	u8 masks[SM5714_TC_INT_NUM];
	u8 pending[SM5714_TC_INT_NUM];
	struct sm5714_tc *tc;
	unsigned int val;
	int i;
	int ret;

	tc = devm_kzalloc(dev, sizeof(*tc), GFP_KERNEL);
	if (!tc)
		return -ENOMEM;
	tc->dev = dev;
	tc->state = SM5714_TC_DETACHED;
	tc->role = USB_ROLE_NONE;
	tc->polling = client->irq <= 0;
	ret = devm_mutex_init(dev, &tc->lock);
	if (ret)
		return ret;
	INIT_DELAYED_WORK(&tc->poll, sm5714_tc_poll);

	tc->regmap = devm_regmap_init_i2c(client, &sm5714_tc_regmap);
	if (IS_ERR(tc->regmap))
		return PTR_ERR(tc->regmap);

	connector = device_get_named_child_node(dev, "connector");
	if (!connector)
		return dev_err_probe(dev, -ENODEV, "no connector node\n");

	tc->monitor_only = fwnode_property_match_string(connector, "power-role", "sink") >= 0;
	tc->pd_enabled = dual_role && !tc->monitor_only && client->irq > 0 &&
			 fwnode_property_present(connector, "sink-pdos") &&
			 !fwnode_property_read_bool(connector, "pd-disable");
	if (tc->pd_enabled && device_property_present(dev, "power-supplies")) {
		tc->charger = devm_power_supply_get_by_reference(dev, "power-supplies");
		if (IS_ERR(tc->charger))
			return dev_err_probe(dev, PTR_ERR(tc->charger), "cannot get VBUS charger\n");
		if (!tc->charger)
			return dev_err_probe(dev, -EPROBE_DEFER, "VBUS charger unavailable\n");
	}
	ret = regmap_read(tc->regmap, SM5714_TC_CC_CNTL1, &tc->boot_cc_cntl1);
	if (ret)
		return dev_err_probe(dev, ret, "no answer\n");
	tc->boot_water_check = device_property_read_bool(dev, "siliconmitus,boot-water-check");
	if (tc->monitor_only) {
		tc->port_type = TYPEC_PORT_SNK;
		tc->polling = true;
	} else {
		tc->vbus = devm_regulator_get(dev, "vbus");
		if (IS_ERR(tc->vbus))
			return dev_err_probe(dev, PTR_ERR(tc->vbus), "no VBUS out\n");
		if (!tc->pd_enabled) {
			tc->role_sw = fwnode_usb_role_switch_get(connector);
			if (IS_ERR_OR_NULL(tc->role_sw))
				return dev_err_probe(dev, tc->role_sw ? PTR_ERR(tc->role_sw) :
						     -EPROBE_DEFER, "no USB role switch\n");
		}
	}

	supply_config.drv_data = tc;
	supply_config.fwnode = dev_fwnode(dev);
	tc->supply = devm_power_supply_register(dev, &sm5714_tc_supply_desc, &supply_config);
	if (IS_ERR(tc->supply)) {
		ret = dev_err_probe(dev, PTR_ERR(tc->supply), "cannot register port health\n");
		goto put_role_switch;
	}
	if (tc->boot_water_check) {
		ret = sm5714_tc_enable_water_detection(tc);
		if (ret) {
			dev_err_probe(dev, ret, "cannot configure water detection\n");
			goto put_role_switch;
		}
	}

	if (!tc->pd_enabled) {
		cap.type = dual_role && !tc->monitor_only ? TYPEC_PORT_DRP : TYPEC_PORT_SNK;
		cap.data = cap.type == TYPEC_PORT_DRP ? TYPEC_PORT_DRD : TYPEC_PORT_UFP;
		cap.revision = USB_TYPEC_REV_1_2;
		cap.prefer_role = TYPEC_NO_PREFERRED_ROLE;
		cap.orientation_aware = true;
		cap.fwnode = connector;
		cap.driver_data = tc;
		if (cap.type == TYPEC_PORT_DRP)
			cap.ops = &sm5714_tc_typec_ops;
		tc->port = typec_register_port(dev, &cap);
		if (IS_ERR(tc->port)) {
			ret = dev_err_probe(dev, PTR_ERR(tc->port), "cannot register the port\n");
			goto put_role_switch;
		}
	}
	ret = devm_add_action_or_reset(dev, sm5714_tc_remove_action, tc);
	if (ret)
		return ret;
	i2c_set_clientdata(client, tc);

	if (tc->monitor_only && client->irq <= 0) {
		guard(mutex)(&tc->lock);
		sm5714_tc_update_and_queue(tc);
		return 0;
	}

	ret = regmap_bulk_read(tc->regmap, SM5714_TC_INT_MASK1,
			       tc->boot_irq_masks, sizeof(tc->boot_irq_masks));
	if (ret)
		return dev_err_probe(dev, ret, "cannot save interrupt masks\n");
	tc->restore_irq_masks = true;

	/* the interrupts listened to; those the bootloader left, cleared */
	memset(masks, 0xff, sizeof(masks));
	masks[0] = 0xff & ~SM5714_TC_INT1_OPEN;
	masks[1] = 0xff & ~(SM5714_TC_INT2_SRC_ADV_CHG | SM5714_TC_INT2_VBUS_0V);
	masks[2] = 0xff & ~(SM5714_TC_STATUS3_FAULT | SM5714_TC_INT3_WATER_RELEASE);
	masks[4] = 0xff & ~(SM5714_TC_STATUS5_SBU_OVP | SM5714_TC_INT5_CC_ABNORMAL);
	if (tc->pd_enabled) {
		for (i = 0; i < ARRAY_SIZE(sm5714_pd_registers); i++) {
			ret = regmap_read(tc->regmap, sm5714_pd_registers[i], &val);
			if (ret)
				return dev_err_probe(dev, ret, "cannot save PD settings\n");
			tc->boot_pd_regs[i] = val;
		}
		tc->restore_pd_regs = true;
		masks[1] &= ~SM5714_TC_INT2_VCONN_DISCHG;
		masks[2] &= ~SM5714_TC_INT3_VCONN_OCP;
		masks[3] &= ~(SM5714_TC_INT4_RX_DONE | SM5714_TC_INT4_TX_DONE |
			      SM5714_TC_INT4_TX_ERR | SM5714_TC_INT4_HARD_RESET_RX |
			      SM5714_TC_INT4_HARD_RESET_DONE | SM5714_TC_INT4_TX_DISCARD);
	}
	ret = regmap_bulk_write(tc->regmap, SM5714_TC_INT_MASK1, masks,
				sizeof(masks));
	if (ret)
		return dev_err_probe(dev, ret, "cannot set the interrupts\n");
	sm5714_tc_read_ints(tc, pending);

	if (!tc->monitor_only && !tc->pd_enabled) {
		ret = sm5714_tc_set_port_type(tc, cap.type);
		if (ret)
			return dev_err_probe(dev, ret, "cannot configure the CC port type\n");
	}

	ret = devm_device_init_wakeup(dev);
	if (ret)
		return ret;
	mutex_lock(&tc->lock);
	sm5714_tc_update_and_queue(tc);
	mutex_unlock(&tc->lock);

	if (tc->pd_enabled) {
		struct tcpm_port *tcpm = sm5714_pd_register(tc, connector);

		if (IS_ERR(tcpm))
			return dev_err_probe(dev, PTR_ERR(tcpm), "cannot register the PD port\n");
		scoped_guard(mutex, &tc->lock)
			tc->tcpm = tcpm;
		ret = devm_add_action_or_reset(dev, sm5714_pd_remove_action, tc);
		if (ret)
			return ret;
	}

	if (client->irq > 0) {
		ret = devm_request_threaded_irq(dev, client->irq, NULL,
						sm5714_tc_irq, IRQF_ONESHOT,
						dev_name(dev), tc);
		if (ret)
			return dev_err_probe(dev, ret, "no interrupt\n");
		/* Let a connector event wake the phone. */
		ret = devm_pm_set_wake_irq(dev, client->irq);
		if (ret)
			dev_warn(dev, "no wake-up by the interrupt (%d)\n", ret);
	} else {
		dev_info(dev, "no interrupt: CC is looked at every second\n");
	}

	scoped_guard(mutex, &tc->lock)
		tc->ready = true;
	return 0;

put_role_switch:
	usb_role_switch_put(tc->role_sw);
	return ret;
}

static void sm5714_tc_shutdown(struct i2c_client *client)
{
	struct sm5714_tc *tc = i2c_get_clientdata(client);

	if (tc)
		sm5714_tc_stop(tc);
}

/* Keep the handler from touching I2C and switching USB roles until the
 * whole system has resumed. The IRQ remains armed as a wake source.
 */
static int sm5714_tc_prepare(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);

	if (client->irq > 0)
		disable_irq(client->irq);
	return 0;
}

static void sm5714_tc_complete(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);

	if (client->irq > 0)
		enable_irq(client->irq);
}

static const struct dev_pm_ops sm5714_tc_pm_ops = {
	.prepare = pm_sleep_ptr(sm5714_tc_prepare),
	.complete = pm_sleep_ptr(sm5714_tc_complete),
};

static const struct of_device_id sm5714_tc_of_match[] = {
	{ .compatible = "siliconmitus,sm5714-typec" },
	{ }
};
MODULE_DEVICE_TABLE(of, sm5714_tc_of_match);

static struct i2c_driver sm5714_tc_driver = {
	.driver = {
		.name = "sm5714-typec",
		.of_match_table = sm5714_tc_of_match,
		.pm = pm_sleep_ptr(&sm5714_tc_pm_ops),
	},
	.probe = sm5714_tc_probe,
	.shutdown = sm5714_tc_shutdown,
};
module_i2c_driver(sm5714_tc_driver);

MODULE_DESCRIPTION("Silicon Mitus SM5714 USB Type-C and Power Delivery port");
MODULE_LICENSE("GPL");
