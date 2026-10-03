// SPDX-License-Identifier: GPL-2.0-only
/*
 * The Type-C port of the Silicon Mitus SM5714 (charger, fuel gauge, USB
 * switch and a Type-C/PD block in one chip, found in the Samsung Galaxy
 * A13 SM-A137F): its CC logic only, for USB OTG.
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
 * USB PD is not spoken: the chip's PD block is left as the bootloader left
 * it, and a PD source gives its 5 V default. Nor is the role ever swapped
 * once attached.
 *
 * A sink-only connector can report CC state without reconfiguring the
 * USB data role or driving VBUS.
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
#define SM5714_TC_CC_CNTL1		0x29
/* 0: dual role, 1: sink only, 2: source only */
#define  SM5714_TC_CC_PORT		GENMASK(3, 2)
#define   SM5714_TC_PORT_DRP		0
#define   SM5714_TC_PORT_SNK		1
#define   SM5714_TC_PORT_SRC		2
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

static const char * const sm5714_tc_states[] = {
	[SM5714_TC_DETACHED] = "nothing",
	[SM5714_TC_SINK] = "a source (the phone a device)",
	[SM5714_TC_SOURCE] = "a sink (VBUS out, the phone a host)",
	[SM5714_TC_AUDIO] = "an audio accessory",
	[SM5714_TC_DEBUG] = "a debug accessory",
};

struct sm5714_tc {
	struct device *dev;
	struct regmap *regmap;
	struct regulator *vbus;
	struct usb_role_switch *role_sw;
	struct typec_port *port;
	struct typec_partner *partner;
	struct power_supply *supply;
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
	bool restore_irq_masks;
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
	if (ret || tc->polling || tc->port_fault)
		queue_delayed_work(system_freezable_wq, &tc->poll, SM5714_TC_POLL);
}

/* the interrupts cleared: whether any was raised */
static bool sm5714_tc_clear(struct sm5714_tc *tc)
{
	u8 ints[SM5714_TC_INT_NUM] = {};
	int i;

	if (regmap_bulk_read(tc->regmap, SM5714_TC_INT1, ints, sizeof(ints)))
		return false;
	for (i = 0; i < SM5714_TC_INT_NUM; i++)
		if (ints[i])
			return true;
	return false;
}

/*
 * None raised: not this chip's (or a line held low otherwise), told so,
 * so that a stuck line ends up disabled rather than looked at forever
 */
static irqreturn_t sm5714_tc_irq(int irq, void *data)
{
	struct sm5714_tc *tc = data;
	bool raised;

	guard(mutex)(&tc->lock);
	raised = sm5714_tc_clear(tc);
	if (!tc->stopped)
		sm5714_tc_update_and_queue(tc);
	return raised ? IRQ_HANDLED : IRQ_NONE;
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

	memset(masks, 0xff, sizeof(masks));
	scoped_guard(mutex, &tc->lock) {
		if (tc->stopped)
			return;
		tc->stopped = true;
		sm5714_tc_restore_sbu_bias(tc);
		if (tc->restore_irq_masks)
			regmap_bulk_write(tc->regmap, SM5714_TC_INT_MASK1,
					  tc->boot_irq_masks, sizeof(tc->boot_irq_masks));
		if (!tc->monitor_only) {
			sm5714_tc_role(tc, USB_ROLE_DEVICE);
			sm5714_tc_vbus(tc, false);
			pm_relax(tc->dev);
			tc->state = SM5714_TC_DETACHED;
			if (!tc->restore_irq_masks)
				regmap_bulk_write(tc->regmap, SM5714_TC_INT_MASK1, masks, sizeof(masks));
			regmap_write(tc->regmap, SM5714_TC_CC_CNTL1, tc->boot_cc_cntl1);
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
	typec_unregister_port(tc->port);
	usb_role_switch_put(tc->role_sw);
}

static int sm5714_tc_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct typec_capability cap = {};
	struct fwnode_handle *connector;
	u8 masks[SM5714_TC_INT_NUM];
	struct sm5714_tc *tc;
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
	ret = regmap_read(tc->regmap, SM5714_TC_CC_CNTL1, &tc->boot_cc_cntl1);
	if (ret) {
		dev_err_probe(dev, ret, "no answer\n");
		goto put_connector;
	}
	tc->boot_water_check = device_property_read_bool(dev, "siliconmitus,boot-water-check");
	if (tc->monitor_only) {
		tc->port_type = TYPEC_PORT_SNK;
		tc->polling = true;
	} else {
		tc->vbus = devm_regulator_get(dev, "vbus");
		if (IS_ERR(tc->vbus)) {
			ret = dev_err_probe(dev, PTR_ERR(tc->vbus), "no VBUS out\n");
			goto put_connector;
		}
		tc->role_sw = fwnode_usb_role_switch_get(connector);
		if (IS_ERR_OR_NULL(tc->role_sw)) {
			ret = dev_err_probe(dev, tc->role_sw ? PTR_ERR(tc->role_sw) :
					    -EPROBE_DEFER, "no USB role switch\n");
			goto put_connector;
		}
	}

	if (tc->monitor_only || tc->boot_water_check) {
		struct power_supply_config config = {
			.drv_data = tc,
			.fwnode = dev_fwnode(dev),
		};

		tc->supply = devm_power_supply_register(dev, &sm5714_tc_supply_desc, &config);
		if (IS_ERR(tc->supply)) {
			ret = dev_err_probe(dev, PTR_ERR(tc->supply), "cannot register port health\n");
			goto put_role_switch;
		}
	}
	if (tc->boot_water_check) {
		ret = sm5714_tc_enable_water_detection(tc);
		if (ret) {
			dev_err_probe(dev, ret, "cannot configure water detection\n");
			goto put_role_switch;
		}
	}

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
	fwnode_handle_put(connector);
	if (IS_ERR(tc->port)) {
		usb_role_switch_put(tc->role_sw);
		return dev_err_probe(dev, PTR_ERR(tc->port),
				     "cannot register the port\n");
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

	if (tc->supply) {
		ret = regmap_bulk_read(tc->regmap, SM5714_TC_INT_MASK1,
				       tc->boot_irq_masks, sizeof(tc->boot_irq_masks));
		if (ret)
			return dev_err_probe(dev, ret, "cannot save interrupt masks\n");
		tc->restore_irq_masks = true;
	}

	/* the interrupts listened to; those the bootloader left, cleared */
	memset(masks, 0xff, sizeof(masks));
	masks[0] = 0xff & ~SM5714_TC_INT1_OPEN;
	masks[1] = 0xff & ~(SM5714_TC_INT2_SRC_ADV_CHG | SM5714_TC_INT2_VBUS_0V);
	masks[2] = 0xff & ~(SM5714_TC_STATUS3_FAULT | SM5714_TC_INT3_WATER_RELEASE);
	masks[4] = 0xff & ~(SM5714_TC_STATUS5_SBU_OVP | SM5714_TC_INT5_CC_ABNORMAL);
	ret = regmap_bulk_write(tc->regmap, SM5714_TC_INT_MASK1, masks,
				sizeof(masks));
	if (ret)
		return dev_err_probe(dev, ret, "cannot set the interrupts\n");
	sm5714_tc_clear(tc);

	if (!tc->monitor_only) {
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

	guard(mutex)(&tc->lock);
	tc->ready = true;
	return 0;

put_role_switch:
	usb_role_switch_put(tc->role_sw);
put_connector:
	fwnode_handle_put(connector);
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

MODULE_DESCRIPTION("Silicon Mitus SM5714 Type-C port (CC only)");
MODULE_LICENSE("GPL");
