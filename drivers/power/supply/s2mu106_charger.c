// SPDX-License-Identifier: GPL-2.0-only
/* Samsung S2MU106 switching charger status, input measurements and limits. */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/regulator/driver.h>

#define S2MU106_STATUS0			0x0e
#define S2MU106_CHGIN_STATUS		GENMASK(2, 0)
#define S2MU106_STATUS1			0x0f
#define S2MU106_CHARGE_FAULT		GENMASK(7, 4)
#define S2MU106_FAULT_WD_SUSPEND		1
#define S2MU106_FAULT_WD_RESET		2
#define S2MU106_FAULT_THERMAL_SHUTDOWN	3
#define S2MU106_CHARGE_DONE		BIT(0)
#define S2MU106_STATUS2			0x10
#define S2MU106_OTG_STATUS		GENMASK(7, 6)
#define S2MU106_OTG_OVERCURRENT		0x80
#define S2MU106_STATUS3			0x11
#define S2MU106_BAT_STATUS		GENMASK(3, 1)
#define S2MU106_BAT_PRESENT		BIT(0)
#define S2MU106_CTRL0			0x18
#define S2MU106_CTRL0_MODE		GENMASK(3, 0)
#define S2MU106_MODE_OFF		0
#define S2MU106_MODE_BUCK		1
#define S2MU106_MODE_OTG		6
#define S2MU106_MODE_CHARGE		3
#define S2MU106_CTRL1			0x19
#define S2MU106_INPUT_CURRENT		GENMASK(6, 0)
#define S2MU106_INPUT_MAX_CODE		0x76
#define S2MU106_INPUT_MIN_UA		50000
#define S2MU106_INPUT_STEP_UA		25000
#define S2MU106_CTRL3			0x1b
#define S2MU106_OTG_CURRENT		GENMASK(3, 2)
#define S2MU106_OTG_CURRENT_1200MA	2
#define S2MU106_OTG_SWITCH		GENMASK(5, 4)
#define S2MU106_OTG_SWITCH_ALWAYS_ON	0x20
#define S2MU106_OTG_SWITCH_DEFAULT	0x10
#define S2MU106_CTRL5			0x1d
#define S2MU106_CHARGE_VOLTAGE		GENMASK(6, 0)
#define S2MU106_CTRL7			0x1f
#define S2MU106_CHARGE_CURRENT		GENMASK(5, 0)
#define S2MU106_CTRL9			0x21
#define S2MU106_QBAT_OFF_ON_OCP		BIT(4)
#define S2MU106_CTRL10			0x22
#define S2MU106_FIRST_TOPOFF_CURRENT	GENMASK(7, 4)
#define S2MU106_BUCK_SYNC		0x3a
#define S2MU106_BUCK_SYNC_MODE		GENMASK(1, 0)
#define S2MU106_BUCK_ASYNC		3
#define S2MU106_INPUT_SENSE		0x3b
#define S2MU106_INPUT_SENSE_MASK		GENMASK(3, 2)
#define S2MU106_INPUT_SENSE_ON		BIT(2)
#define S2MU106_OTG_DEBOUNCE		0x94
#define S2MU106_OTG_DEBOUNCE_MASK	GENMASK(3, 2)
#define S2MU106_OTG_DEBOUNCE_15MS	0x0c
#define S2MU106_POLL_INTERVAL		(5 * HZ)

#define S2MU106_MUIC_ADDRESS		0x3e
#define S2MU106_AFC_INT_MASK		0x08
#define S2MU106_AFC_STATUS		0x10
#define S2MU106_AFC_DN_HIGH		BIT(4)
#define S2MU106_AFC_DN_RESISTOR		BIT(5)
#define S2MU106_AFC_CTRL1		0x2b
#define S2MU106_AFC_LINE_MONITOR		(BIT(7) | BIT(0))
#define S2MU106_AFC_GROUND_LINES		(BIT(3) | BIT(1))
#define S2MU106_AFC_ID_MONITOR		BIT(6)
#define S2MU106_AFC_CTRL2		0x2c
#define S2MU106_AFC_DP_600MV		BIT(1)
#define S2MU106_AFC_DN_TEST		BIT(2)
#define S2MU106_MUIC_DEVICE_TYPE1	0x47
#define S2MU106_MUIC_TYPE1_DCP		BIT(6)
#define S2MU106_MUIC_TYPE1_CDP		BIT(5)
#define S2MU106_MUIC_TYPE1_SDP		BIT(2)
#define S2MU106_MUIC_DEVICE_TYPE2	0x48
#define S2MU106_MUIC_TYPE2_JIG		GENMASK(3, 0)
#define S2MU106_MUIC_DEVICE_TYPE3	0x49
#define S2MU106_MUIC_USB_OVP		BIT(6)
#define S2MU106_MUIC_VBUS_STATUS	0x4e
#define S2MU106_MUIC_VBUS_WAKEUP	BIT(1)

#define S2MU106_AFC_OTP3		0x68
#define S2MU106_AFC_TEST_THRESHOLDS	0x48
#define S2MU106_AFC_OTP6		0x6b
#define S2MU106_AFC_IDM_ON		BIT(6)
#define S2MU106_MUIC_CTRL1		0x6d
#define S2MU106_MUIC_AUTO_SWITCH	BIT(2)
#define S2MU106_MUIC_MANUAL_SW		0x70
#define S2MU106_MUIC_DP_DM		GENMASK(7, 2)
#define S2MU106_MUIC_DP_DM_USB		0x24
#define S2MU106_MUIC_RID_DISCHARGE	0x7f
#define S2MU106_MUIC_USB_OVP_ENABLE	BIT(5)
#define S2MU106_MUIC_BC12_DISABLE	BIT(6)

#define S2MU106_PM_INT1_MASK		0x0d
#define S2MU106_PM_VCHGIN		0x12
#define S2MU106_PM_VGPADC		0x1e
#define S2MU106_PM_ICHGIN		0x20
#define S2MU106_PM_REQ_BOX_CO1		0x5f
#define S2MU106_PM_REQ_BOX_CO2		0x60
#define S2MU106_PM_CTRL4			0x64
#define S2MU106_PM_GPADC_MODE		GENMASK(6, 5)
#define S2MU106_PM_GPADC_VOLTAGE		0x60
#define S2MU106_PM_GPADC_ENABLE		BIT(1)
#define S2MU106_PM_GPADC_IRQ		BIT(1)
#define S2MU106_PM_HYST_LEVEL4		0xa6
#define S2MU106_PM_GPADC_HYST		GENMASK(6, 4)
#define S2MU106_PM_SBU_DRY_UV		100000
#define S2MU106_VSAFE0V_UV		800000
#define S2MU106_OTG_MIN_UV		4000000
#define S2MU106_OTG_MAX_UV		5500000
#define S2MU106_PM_CHGIN_ENABLE		BIT(7)

static const u8 s2mu106_meter_control[] = {
	S2MU106_PM_REQ_BOX_CO1,
	S2MU106_PM_REQ_BOX_CO2,
};

struct s2mu106_otg_register {
	u8 reg;
	u8 mask;
};

/* Turn off boost before restoring switch protection or data routing. */
static const struct s2mu106_otg_register s2mu106_otg_charger_regs[] = {
	{ S2MU106_CTRL0, S2MU106_CTRL0_MODE },
	{ S2MU106_CTRL9, S2MU106_QBAT_OFF_ON_OCP },
	{ S2MU106_CTRL3, S2MU106_OTG_SWITCH | S2MU106_OTG_CURRENT },
	{ S2MU106_INPUT_SENSE, S2MU106_INPUT_SENSE_MASK },
	{ S2MU106_OTG_DEBOUNCE, S2MU106_OTG_DEBOUNCE_MASK },
};

static const struct s2mu106_otg_register s2mu106_otg_muic_regs[] = {
	{ S2MU106_MUIC_MANUAL_SW, S2MU106_MUIC_DP_DM },
	{ S2MU106_MUIC_CTRL1, S2MU106_MUIC_AUTO_SWITCH },
	{ S2MU106_MUIC_RID_DISCHARGE, S2MU106_MUIC_USB_OVP_ENABLE | S2MU106_MUIC_BC12_DISABLE },
};

static const struct s2mu106_otg_register s2mu106_otg_probe_regs[] = {
	{ S2MU106_AFC_CTRL2, U8_MAX },
	{ S2MU106_AFC_CTRL1, U8_MAX },
	{ S2MU106_AFC_OTP6, S2MU106_AFC_IDM_ON },
	{ S2MU106_AFC_OTP3, U8_MAX },
	{ S2MU106_AFC_INT_MASK, U8_MAX },
	{ S2MU106_PM_CTRL4, S2MU106_PM_GPADC_MODE },
	{ S2MU106_PM_REQ_BOX_CO1, S2MU106_PM_GPADC_ENABLE },
	{ S2MU106_PM_HYST_LEVEL4, S2MU106_PM_GPADC_HYST },
	{ S2MU106_PM_INT1_MASK, S2MU106_PM_GPADC_IRQ },
};

struct s2mu106_charger {
	struct i2c_client *client;
	struct i2c_client *muic;
	struct power_supply *psy;
	struct delayed_work poll;
	struct mutex otg_lock;
	u8 charger_saved[ARRAY_SIZE(s2mu106_otg_charger_regs)];
	u8 muic_saved[ARRAY_SIZE(s2mu106_otg_muic_regs)];
	u8 probe_saved[ARRAY_SIZE(s2mu106_otg_probe_regs)];
	bool restore_otg;
	bool restore_probe;
	bool otg_on;
	bool direct_isolated;
	u8 direct_sync;
	bool stopping;
	u8 last_state[3];
	enum power_supply_usb_type last_usb_type;
	bool meter_owned[ARRAY_SIZE(s2mu106_meter_control)];
	bool meter_ready;
};

static void s2mu106_meter_stop(void *data)
{
	struct s2mu106_charger *chg = data;
	unsigned int i;
	int state, ret;

	for (i = 0; i < ARRAY_SIZE(s2mu106_meter_control); i++) {
		if (!chg->meter_owned[i])
			continue;
		state = i2c_smbus_read_byte_data(chg->muic, s2mu106_meter_control[i]);
		ret = state < 0 ? state :
		      i2c_smbus_write_byte_data(chg->muic, s2mu106_meter_control[i],
						state & ~S2MU106_PM_CHGIN_ENABLE);
		if (ret)
			dev_warn(&chg->client->dev, "cannot restore power meter register %#x: %d\n",
				 s2mu106_meter_control[i], ret);
		else
			chg->meter_owned[i] = false;
	}
}

static int s2mu106_meter_start(struct s2mu106_charger *chg)
{
	unsigned int i;
	int ret;

	if (!i2c_check_functionality(chg->client->adapter, I2C_FUNC_SMBUS_READ_WORD_DATA))
		return -EOPNOTSUPP;
	ret = devm_add_action_or_reset(&chg->client->dev, s2mu106_meter_stop, chg);
	if (ret)
		return ret;

	/* Request only the original CHGIN voltage and current conversions. */
	for (i = 0; i < ARRAY_SIZE(s2mu106_meter_control); i++) {
		ret = i2c_smbus_read_byte_data(chg->muic, s2mu106_meter_control[i]);
		if (ret < 0)
			goto stop;
		if (ret & S2MU106_PM_CHGIN_ENABLE)
			continue;
		chg->meter_owned[i] = true;
		ret = i2c_smbus_write_byte_data(chg->muic, s2mu106_meter_control[i],
						ret | S2MU106_PM_CHGIN_ENABLE);
		if (ret)
			goto stop;
	}
	chg->meter_ready = true;
	return 0;

stop:
	s2mu106_meter_stop(chg);
	return ret;
}

static int s2mu106_meter_read(struct s2mu106_charger *chg, u8 reg, int scale)
{
	int ret;

	if (!chg->meter_ready)
		return -ENODATA;
	/* The 12-bit result occupies the high bits of two consecutive bytes. */
	ret = i2c_smbus_read_word_swapped(chg->muic, reg);
	return ret < 0 ? ret : (ret >> 4) * scale;
}

static int s2mu106_update_bits(struct i2c_client *client, u8 reg, u8 mask, u8 value)
{
	int old, next;

	old = i2c_smbus_read_byte_data(client, reg);
	if (old < 0)
		return old;
	next = (old & ~mask) | (value & mask);
	return next == old ? 0 : i2c_smbus_write_byte_data(client, reg, next);
}

static int s2mu106_otg_save(struct i2c_client *client,
			    const struct s2mu106_otg_register *regs, u8 *values, size_t count)
{
	int ret;

	for (size_t i = 0; i < count; i++) {
		ret = i2c_smbus_read_byte_data(client, regs[i].reg);
		if (ret < 0)
			return ret;
		values[i] = ret;
	}
	return 0;
}

static int s2mu106_otg_restore(struct i2c_client *client,
			       const struct s2mu106_otg_register *regs,
			       const u8 *values, size_t count)
{
	int ret, first_error = 0;

	for (size_t i = 0; i < count; i++) {
		ret = s2mu106_update_bits(client, regs[i].reg, regs[i].mask, values[i]);
		if (ret && !first_error)
			first_error = ret;
	}
	return first_error;
}

static int s2mu106_check_vsafe0v(struct s2mu106_charger *chg)
{
	int voltage, vbus;

	vbus = i2c_smbus_read_byte_data(chg->muic, S2MU106_MUIC_VBUS_STATUS);
	if (vbus < 0)
		return vbus;
	voltage = s2mu106_meter_read(chg, S2MU106_PM_VCHGIN, 5000);
	if (voltage < 0)
		return voltage;
	if ((vbus & S2MU106_MUIC_VBUS_WAKEUP) || voltage >= S2MU106_VSAFE0V_UV)
		return -EBUSY;
	return 0;
}

static int s2mu106_sbu_start(struct s2mu106_charger *chg)
{
	struct i2c_client *muic = chg->muic;
	int ret;

	ret = s2mu106_update_bits(muic, S2MU106_PM_INT1_MASK,
				  S2MU106_PM_GPADC_IRQ, S2MU106_PM_GPADC_IRQ);
	if (!ret)
		ret = s2mu106_update_bits(muic, S2MU106_PM_HYST_LEVEL4,
					  S2MU106_PM_GPADC_HYST, S2MU106_PM_GPADC_HYST);
	if (!ret)
		ret = s2mu106_update_bits(muic, S2MU106_PM_CTRL4,
					  S2MU106_PM_GPADC_MODE, S2MU106_PM_GPADC_VOLTAGE);
	if (!ret)
		ret = s2mu106_update_bits(muic, S2MU106_PM_REQ_BOX_CO1,
					  S2MU106_PM_GPADC_ENABLE, S2MU106_PM_GPADC_ENABLE);
	return ret;
}

static int s2mu106_check_sbu(struct s2mu106_charger *chg)
{
	int ret;

	ret = s2mu106_sbu_start(chg);
	if (ret)
		return ret;

	/*
	 * Use the stock settling period and dry threshold. For USB-only OTG,
	 * require all six settled samples to stay below the dry threshold.
	 */
	for (int i = 0; i < 10; i++) {
		usleep_range(5000, 5100);
		ret = s2mu106_meter_read(chg, S2MU106_PM_VGPADC, 2500);
		if (ret < 0)
			return ret;
		if (i >= 4 && ret >= S2MU106_PM_SBU_DRY_UV)
			return -EACCES;
	}
	return 0;
}

/* The first AFC test watches D- while applying 0.6 V to D+. */
static int s2mu106_check_data_lines(struct i2c_client *muic)
{
	int ret;

	ret = i2c_smbus_write_byte_data(muic, S2MU106_AFC_INT_MASK, U8_MAX);
	if (!ret)
		ret = i2c_smbus_write_byte_data(muic, S2MU106_AFC_CTRL1, S2MU106_AFC_LINE_MONITOR);
	if (ret)
		return ret;

	for (int i = 0; i < 10; i++) {
		ret = i2c_smbus_read_byte_data(muic, S2MU106_AFC_STATUS);
		if (ret < 0)
			return ret;
		if (!(ret & S2MU106_AFC_DN_HIGH))
			break;
		ret = i2c_smbus_write_byte_data(muic, S2MU106_AFC_CTRL1,
						S2MU106_AFC_LINE_MONITOR |
						S2MU106_AFC_GROUND_LINES);
		if (ret)
			return ret;
		usleep_range(20000, 21000);
		ret = i2c_smbus_write_byte_data(muic, S2MU106_AFC_CTRL1, S2MU106_AFC_LINE_MONITOR);
		if (ret)
			return ret;
		usleep_range(10000, 11000);
	}

	ret = i2c_smbus_write_byte_data(muic, S2MU106_AFC_OTP3, S2MU106_AFC_TEST_THRESHOLDS);
	if (ret)
		return ret;
	usleep_range(10000, 11000);
	ret = i2c_smbus_write_byte_data(muic, S2MU106_AFC_CTRL2, S2MU106_AFC_DP_600MV);
	if (ret)
		return ret;
	msleep(80);
	ret = i2c_smbus_read_byte_data(muic, S2MU106_AFC_STATUS);
	if (ret < 0)
		return ret;
	if (!(ret & S2MU106_AFC_DN_HIGH))
		return 0;

	/* Samsung confirms a high D- reading with the resistor detector. */
	ret = s2mu106_update_bits(muic, S2MU106_AFC_OTP6, S2MU106_AFC_IDM_ON, S2MU106_AFC_IDM_ON);
	if (!ret)
		ret = i2c_smbus_write_byte_data(muic, S2MU106_AFC_CTRL2, S2MU106_AFC_DN_TEST);
	if (!ret)
		ret = i2c_smbus_write_byte_data(muic, S2MU106_AFC_CTRL1,
						S2MU106_AFC_LINE_MONITOR | S2MU106_AFC_ID_MONITOR);
	if (ret)
		return ret;
	usleep_range(20000, 21000);
	ret = i2c_smbus_read_byte_data(muic, S2MU106_AFC_STATUS);
	return ret < 0 ? ret : (ret & S2MU106_AFC_DN_RESISTOR) ? 0 : -EACCES;
}

static int s2mu106_restore_probe(struct s2mu106_charger *chg)
{
	int ret;

	if (!chg->restore_probe)
		return 0;
	ret = s2mu106_otg_restore(chg->muic, s2mu106_otg_probe_regs, chg->probe_saved,
				  ARRAY_SIZE(s2mu106_otg_probe_regs));
	if (!ret)
		chg->restore_probe = false;
	return ret;
}

static int s2mu106_otg_off(struct s2mu106_charger *chg)
{
	int ret, restore;

	WRITE_ONCE(chg->otg_on, false);
	if (!chg->restore_otg)
		return 0;
	ret = s2mu106_update_bits(chg->client, S2MU106_CTRL0,
				  S2MU106_CTRL0_MODE, chg->charger_saved[0]);
	if (ret)
		return ret;
	ret = s2mu106_otg_restore(chg->client, s2mu106_otg_charger_regs + 1,
				  chg->charger_saved + 1, ARRAY_SIZE(s2mu106_otg_charger_regs) - 1);
	restore = s2mu106_restore_probe(chg);
	if (!ret)
		ret = restore;
	/*
	 * Leave D+/D- open until the temporary AFC monitor has been restored.
	 * A failed restore can be retried without bringing VBUS up again.
	 */
	if (!restore)
		restore = s2mu106_otg_restore(chg->muic, s2mu106_otg_muic_regs, chg->muic_saved,
					      ARRAY_SIZE(s2mu106_otg_muic_regs));
	if (!ret)
		ret = restore;
	if (!ret)
		chg->restore_otg = false;
	return ret;
}

static int s2mu106_otg_preflight(struct s2mu106_charger *chg)
{
	struct i2c_client *muic = chg->muic;
	int ret, restore;

	ret = s2mu106_otg_save(muic, s2mu106_otg_probe_regs, chg->probe_saved,
			       ARRAY_SIZE(s2mu106_otg_probe_regs));
	if (ret)
		return ret;
	chg->restore_probe = true;
	ret = s2mu106_update_bits(muic, S2MU106_MUIC_RID_DISCHARGE,
				  S2MU106_MUIC_USB_OVP_ENABLE | S2MU106_MUIC_BC12_DISABLE,
				  S2MU106_MUIC_USB_OVP_ENABLE | S2MU106_MUIC_BC12_DISABLE);
	if (!ret)
		ret = s2mu106_update_bits(muic, S2MU106_MUIC_MANUAL_SW, S2MU106_MUIC_DP_DM, 0);
	if (!ret)
		ret = s2mu106_update_bits(muic, S2MU106_MUIC_CTRL1, S2MU106_MUIC_AUTO_SWITCH, 0);
	if (!ret)
		ret = s2mu106_check_sbu(chg);
	if (!ret)
		ret = s2mu106_check_data_lines(muic);
	restore = s2mu106_restore_probe(chg);
	if (ret || restore)
		return ret ?: restore;

	ret = i2c_smbus_read_byte_data(muic, S2MU106_MUIC_DEVICE_TYPE3);
	if (ret < 0)
		return ret;
	if (ret & S2MU106_MUIC_USB_OVP)
		return -EACCES;

	/* Keep SBU voltage monitoring active while we own the source output. */
	chg->restore_probe = true;
	return s2mu106_sbu_start(chg);
}

static int s2mu106_otg_start_boost(struct s2mu106_charger *chg)
{
	struct i2c_client *client = chg->client;
	int ret;

	/* Follow Samsung's switch and current-sense sequence before setting OTG. */
	ret = s2mu106_update_bits(client, S2MU106_CTRL3, S2MU106_OTG_CURRENT | S2MU106_OTG_SWITCH,
				  FIELD_PREP(S2MU106_OTG_CURRENT, S2MU106_OTG_CURRENT_1200MA) |
				  S2MU106_OTG_SWITCH_ALWAYS_ON);
	if (!ret)
		ret = s2mu106_update_bits(client, S2MU106_INPUT_SENSE, S2MU106_INPUT_SENSE_MASK, 0);
	if (ret)
		return ret;
	msleep(30);
	ret = s2mu106_update_bits(client, S2MU106_CTRL9, S2MU106_QBAT_OFF_ON_OCP, 0);
	if (ret)
		return ret;
	usleep_range(10000, 11000);

	ret = s2mu106_check_vsafe0v(chg);
	if (!ret)
		ret = s2mu106_update_bits(client, S2MU106_CTRL0,
					  S2MU106_CTRL0_MODE, S2MU106_MODE_OTG);
	if (ret)
		return ret;
	msleep(20);
	ret = s2mu106_update_bits(client, S2MU106_OTG_DEBOUNCE, S2MU106_OTG_DEBOUNCE_MASK,
				  S2MU106_OTG_DEBOUNCE_15MS);
	if (!ret)
		ret = s2mu106_update_bits(client, S2MU106_CTRL3, S2MU106_OTG_SWITCH,
					  S2MU106_OTG_SWITCH_DEFAULT);
	if (!ret)
		ret = s2mu106_update_bits(client, S2MU106_INPUT_SENSE,
					  S2MU106_INPUT_SENSE_MASK, S2MU106_INPUT_SENSE_ON);
	if (ret)
		return ret;
	msleep(20);
	return 0;
}

static int s2mu106_otg_faults(struct s2mu106_charger *chg, unsigned int *flags)
{
	int ret, voltage, mode;

	*flags = 0;
	mode = i2c_smbus_read_byte_data(chg->client, S2MU106_CTRL0);
	if (mode < 0)
		return mode;
	if (FIELD_GET(S2MU106_CTRL0_MODE, mode) != S2MU106_MODE_OTG)
		*flags |= REGULATOR_ERROR_FAIL;
	ret = i2c_smbus_read_byte_data(chg->client, S2MU106_STATUS2);
	if (ret < 0)
		return ret;
	if ((ret & S2MU106_OTG_STATUS) == S2MU106_OTG_OVERCURRENT)
		*flags |= REGULATOR_ERROR_OVER_CURRENT;
	ret = i2c_smbus_read_byte_data(chg->client, S2MU106_STATUS3);
	if (ret < 0)
		return ret;
	if (!(ret & S2MU106_BAT_PRESENT))
		*flags |= REGULATOR_ERROR_FAIL;

	ret = i2c_smbus_read_byte_data(chg->muic, S2MU106_MUIC_DEVICE_TYPE3);
	if (ret < 0)
		return ret;
	if (ret & S2MU106_MUIC_USB_OVP)
		*flags |= REGULATOR_ERROR_FAIL;
	voltage = s2mu106_meter_read(chg, S2MU106_PM_VGPADC, 2500);
	if (voltage < 0)
		return voltage;
	if (voltage >= S2MU106_PM_SBU_DRY_UV)
		*flags |= REGULATOR_ERROR_FAIL;

	voltage = s2mu106_meter_read(chg, S2MU106_PM_VCHGIN, 5000);
	if (voltage < 0)
		return voltage;
	if (voltage < S2MU106_OTG_MIN_UV)
		*flags |= REGULATOR_ERROR_UNDER_VOLTAGE;
	if (voltage > S2MU106_OTG_MAX_UV)
		*flags |= REGULATOR_ERROR_REGULATION_OUT;
	return 0;
}

static int s2mu106_otg_enable(struct regulator_dev *rdev)
{
	struct s2mu106_charger *chg = rdev_get_drvdata(rdev);
	unsigned int flags, mode;
	int ret;

	guard(mutex)(&chg->otg_lock);
	if (!chg->meter_ready)
		return -ENODATA;
	if (chg->stopping || chg->restore_otg || chg->direct_isolated)
		return -EBUSY;
	ret = s2mu106_check_vsafe0v(chg);
	if (ret)
		return ret;
	ret = i2c_smbus_read_byte_data(chg->client, S2MU106_STATUS3);
	if (ret < 0)
		return ret;
	if (!(ret & S2MU106_BAT_PRESENT))
		return -ENODEV;

	ret = s2mu106_otg_save(chg->client, s2mu106_otg_charger_regs, chg->charger_saved,
			       ARRAY_SIZE(s2mu106_otg_charger_regs));
	if (ret)
		return ret;
	mode = FIELD_GET(S2MU106_CTRL0_MODE, chg->charger_saved[0]);
	if (mode != S2MU106_MODE_OFF && mode != S2MU106_MODE_BUCK && mode != S2MU106_MODE_CHARGE)
		return -EBUSY;
	ret = s2mu106_otg_save(chg->muic, s2mu106_otg_muic_regs, chg->muic_saved,
			       ARRAY_SIZE(s2mu106_otg_muic_regs));
	if (ret)
		return ret;

	chg->restore_otg = true;
	ret = s2mu106_otg_preflight(chg);
	if (!ret)
		ret = s2mu106_otg_start_boost(chg);
	if (!ret)
		ret = s2mu106_otg_faults(chg, &flags);
	if (!ret && flags)
		ret = -EIO;
	if (!ret)
		ret = s2mu106_update_bits(chg->muic, S2MU106_MUIC_MANUAL_SW,
					  S2MU106_MUIC_DP_DM, S2MU106_MUIC_DP_DM_USB);
	if (ret) {
		if (s2mu106_otg_off(chg))
			mod_delayed_work(system_freezable_wq, &chg->poll, 0);
		return ret;
	}
	WRITE_ONCE(chg->otg_on, true);
	power_supply_changed(chg->psy);
	return 0;
}

static int s2mu106_otg_disable(struct regulator_dev *rdev)
{
	struct s2mu106_charger *chg = rdev_get_drvdata(rdev);
	int ret;

	guard(mutex)(&chg->otg_lock);
	ret = s2mu106_otg_off(chg);
	if (ret && !chg->stopping)
		mod_delayed_work(system_freezable_wq, &chg->poll, 0);
	power_supply_changed(chg->psy);
	return ret;
}

static int s2mu106_otg_is_enabled(struct regulator_dev *rdev)
{
	struct s2mu106_charger *chg = rdev_get_drvdata(rdev);

	return READ_ONCE(chg->otg_on);
}

static int s2mu106_otg_get_error_flags(struct regulator_dev *rdev, unsigned int *flags)
{
	struct s2mu106_charger *chg = rdev_get_drvdata(rdev);

	guard(mutex)(&chg->otg_lock);
	*flags = 0;
	return chg->otg_on ? s2mu106_otg_faults(chg, flags) : 0;
}

static const struct regulator_ops s2mu106_otg_ops = {
	.enable = s2mu106_otg_enable,
	.disable = s2mu106_otg_disable,
	.is_enabled = s2mu106_otg_is_enabled,
	.get_error_flags = s2mu106_otg_get_error_flags,
};

static const struct regulator_desc s2mu106_otg_desc = {
	.name = "usb-otg-vbus",
	.of_match = "usb-otg-vbus",
	.type = REGULATOR_VOLTAGE,
	.ops = &s2mu106_otg_ops,
	.owner = THIS_MODULE,
	.n_voltages = 1,
	.fixed_uV = 5000000,
};

static void s2mu106_otg_stop(void *data)
{
	struct s2mu106_charger *chg = data;

	guard(mutex)(&chg->otg_lock);
	chg->stopping = true;
	if (s2mu106_otg_off(chg))
		dev_err(&chg->client->dev, "cannot restore OTG registers\n");
}

static int s2mu106_otg_register(struct s2mu106_charger *chg)
{
	struct device *dev = &chg->client->dev;
	struct regulator_config config = { .dev = dev, .driver_data = chg };
	struct device_node *node;
	struct regulator_dev *rdev;

	node = of_get_available_child_by_name(dev->of_node, "usb-otg-vbus");
	if (!node)
		return 0;
	of_node_put(node);
	rdev = devm_regulator_register(dev, &s2mu106_otg_desc, &config);
	return PTR_ERR_OR_ZERO(rdev);
}

static bool s2mu106_chgin_online(unsigned int status)
{
	unsigned int input = FIELD_GET(S2MU106_CHGIN_STATUS, status);

	return input == 3 || input == 5;
}

static int s2mu106_charger_online(struct i2c_client *client)
{
	int state = i2c_smbus_read_byte_data(client, S2MU106_STATUS0);

	if (state < 0)
		return state;
	return s2mu106_chgin_online(state);
}

static enum power_supply_usb_type s2mu106_muic_usb_type(struct i2c_client *muic, bool online)
{
	int vbus, type1, type2;

	if (!online || !muic)
		return POWER_SUPPLY_USB_TYPE_UNKNOWN;

	vbus = i2c_smbus_read_byte_data(muic, S2MU106_MUIC_VBUS_STATUS);
	if (vbus < 0 || !(vbus & S2MU106_MUIC_VBUS_WAKEUP))
		return POWER_SUPPLY_USB_TYPE_UNKNOWN;
	type2 = i2c_smbus_read_byte_data(muic, S2MU106_MUIC_DEVICE_TYPE2);
	if (type2 < 0 || (type2 & S2MU106_MUIC_TYPE2_JIG))
		return POWER_SUPPLY_USB_TYPE_UNKNOWN;

	/* Recognize the same BC1.2 register values as the Samsung MUIC driver. */
	type1 = i2c_smbus_read_byte_data(muic, S2MU106_MUIC_DEVICE_TYPE1);
	switch (type1) {
	case S2MU106_MUIC_TYPE1_DCP:
	case S2MU106_MUIC_TYPE1_DCP | S2MU106_MUIC_TYPE1_CDP:
	case S2MU106_MUIC_TYPE1_DCP | S2MU106_MUIC_TYPE1_SDP:
		return POWER_SUPPLY_USB_TYPE_DCP;
	case S2MU106_MUIC_TYPE1_CDP:
		return POWER_SUPPLY_USB_TYPE_CDP;
	case S2MU106_MUIC_TYPE1_SDP:
		return POWER_SUPPLY_USB_TYPE_SDP;
	default:
		return POWER_SUPPLY_USB_TYPE_UNKNOWN;
	}
}

static int s2mu106_charger_status(struct i2c_client *client)
{
	int mode, state;
	int online = s2mu106_charger_online(client);

	if (online < 0)
		return online;
	if (!online)
		return POWER_SUPPLY_STATUS_DISCHARGING;
	state = i2c_smbus_read_byte_data(client, S2MU106_STATUS1);
	if (state < 0)
		return state;
	if (state & S2MU106_CHARGE_DONE)
		return POWER_SUPPLY_STATUS_FULL;
	mode = i2c_smbus_read_byte_data(client, S2MU106_CTRL0);
	if (mode < 0)
		return mode;
	return FIELD_GET(S2MU106_CTRL0_MODE, mode) == S2MU106_MODE_CHARGE &&
	       !FIELD_GET(S2MU106_CHARGE_FAULT, state) ?
	       POWER_SUPPLY_STATUS_CHARGING : POWER_SUPPLY_STATUS_NOT_CHARGING;
}

static int s2mu106_charger_health(struct i2c_client *client)
{
	int status = i2c_smbus_read_byte_data(client, S2MU106_STATUS1);

	if (status < 0)
		return status;

	switch (FIELD_GET(S2MU106_CHARGE_FAULT, status)) {
	case 0:
		return POWER_SUPPLY_HEALTH_GOOD;
	case S2MU106_FAULT_WD_SUSPEND:
	case S2MU106_FAULT_WD_RESET:
		return POWER_SUPPLY_HEALTH_WATCHDOG_TIMER_EXPIRE;
	case S2MU106_FAULT_THERMAL_SHUTDOWN:
		return POWER_SUPPLY_HEALTH_OVERHEAT;
	default:
		return POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
	}
}

static int s2mu106_charger_get_property(struct power_supply *psy,
					enum power_supply_property prop,
					union power_supply_propval *val)
{
	struct s2mu106_charger *chg = power_supply_get_drvdata(psy);
	struct i2c_client *client = chg->client;
	unsigned int state;
	int ret;

	/* The voltage on CHGIN is our own boost output while sourcing VBUS. */
	if (READ_ONCE(chg->otg_on)) {
		if (prop == POWER_SUPPLY_PROP_ONLINE) {
			val->intval = 0;
			return 0;
		}
		if (prop == POWER_SUPPLY_PROP_STATUS) {
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
			return 0;
		}
		if (prop == POWER_SUPPLY_PROP_USB_TYPE) {
			val->intval = POWER_SUPPLY_USB_TYPE_UNKNOWN;
			return 0;
		}
	}

	switch (prop) {
	case POWER_SUPPLY_PROP_ONLINE:
		ret = s2mu106_charger_online(client);
		break;
	case POWER_SUPPLY_PROP_USB_TYPE:
		ret = s2mu106_charger_online(client);
		if (ret >= 0)
			ret = s2mu106_muic_usb_type(chg->muic, ret);
		break;
	case POWER_SUPPLY_PROP_STATUS:
		ret = s2mu106_charger_status(client);
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		ret = s2mu106_charger_health(client);
		break;
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		ret = i2c_smbus_read_byte_data(client, S2MU106_CTRL0);
		if (ret < 0)
			break;
		state = FIELD_GET(S2MU106_CTRL0_MODE, ret);
		if (state == S2MU106_MODE_CHARGE)
			ret = POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO;
		else if (state == S2MU106_MODE_OFF && READ_ONCE(chg->direct_isolated))
			ret = POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE;
		else
			ret = POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		ret = i2c_smbus_read_byte_data(client, S2MU106_STATUS3);
		if (ret >= 0)
			ret = !!(ret & S2MU106_BAT_PRESENT);
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		ret = s2mu106_meter_read(chg, S2MU106_PM_VCHGIN, 5000);
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		ret = s2mu106_meter_read(chg, S2MU106_PM_ICHGIN, 1000);
		break;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		ret = i2c_smbus_read_byte_data(client, S2MU106_STATUS3);
		if (ret < 0)
			break;
		state = FIELD_GET(S2MU106_BAT_STATUS, ret);
		ret = state == 2 || state == 3 || state == 6 ?
			POWER_SUPPLY_CHARGE_TYPE_FAST : POWER_SUPPLY_CHARGE_TYPE_UNKNOWN;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		ret = i2c_smbus_read_byte_data(client, S2MU106_CTRL1);
		if (ret >= 0) {
			state = min_t(unsigned int, FIELD_GET(S2MU106_INPUT_CURRENT, ret),
				      S2MU106_INPUT_MAX_CODE);
			ret = S2MU106_INPUT_MIN_UA + S2MU106_INPUT_STEP_UA * state;
		}
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		ret = i2c_smbus_read_byte_data(client, S2MU106_CTRL7);
		if (ret >= 0)
			ret = (FIELD_GET(S2MU106_CHARGE_CURRENT, ret) + 1) * 50000;
		break;
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
		ret = i2c_smbus_read_byte_data(client, S2MU106_CTRL10);
		if (ret >= 0)
			ret = 100000 + 25000 * FIELD_GET(S2MU106_FIRST_TOPOFF_CURRENT, ret);
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		ret = i2c_smbus_read_byte_data(client, S2MU106_CTRL5);
		if (ret >= 0)
			ret = 3900000 + 5000 * FIELD_GET(S2MU106_CHARGE_VOLTAGE, ret);
		break;
	default:
		return -EINVAL;
	}
	if (ret < 0)
		return ret;
	val->intval = ret;
	return 0;
}

static int s2mu106_isolate_buck(struct s2mu106_charger *chg)
{
	struct i2c_client *client = chg->client;
	int input, sync, ret, restore;

	if (!chg->meter_ready)
		return -ENODATA;

	input = i2c_smbus_read_byte_data(client, S2MU106_CTRL1);
	if (input < 0)
		return input;
	sync = i2c_smbus_read_byte_data(client, S2MU106_BUCK_SYNC);
	if (sync < 0)
		return sync;

	/* Use the stock buck-off sequence before moving VBUS out of 5 V. */
	ret = s2mu106_update_bits(client, S2MU106_CTRL1, S2MU106_INPUT_CURRENT, 0);
	if (ret)
		return ret;
	msleep(50);
	ret = s2mu106_update_bits(client, S2MU106_BUCK_SYNC, S2MU106_BUCK_SYNC_MODE,
				  S2MU106_BUCK_ASYNC);
	if (!ret) {
		usleep_range(1000, 1100);
		ret = s2mu106_update_bits(client, S2MU106_CTRL0, S2MU106_CTRL0_MODE,
					  S2MU106_MODE_OFF);
	}

	if (ret)
		s2mu106_update_bits(client, S2MU106_BUCK_SYNC, S2MU106_BUCK_SYNC_MODE, sync);
	else {
		chg->direct_sync = sync;
		WRITE_ONCE(chg->direct_isolated, true);
	}
	restore = s2mu106_update_bits(client, S2MU106_CTRL1, S2MU106_INPUT_CURRENT, input);
	if (restore && !ret) {
		s2mu106_update_bits(client, S2MU106_BUCK_SYNC, S2MU106_BUCK_SYNC_MODE, sync);
		if (!s2mu106_update_bits(client, S2MU106_CTRL0, S2MU106_CTRL0_MODE, S2MU106_MODE_CHARGE))
			WRITE_ONCE(chg->direct_isolated, false);
	}
	return ret ?: restore;
}

static int s2mu106_set_charge_behaviour(struct s2mu106_charger *chg, int behaviour)
{
	struct i2c_client *client = chg->client;
	int mode, ret;

	ret = i2c_smbus_read_byte_data(client, S2MU106_CTRL0);
	if (ret < 0)
		return ret;
	mode = FIELD_GET(S2MU106_CTRL0_MODE, ret);
	if (mode != S2MU106_MODE_OFF && mode != S2MU106_MODE_BUCK &&
	    mode != S2MU106_MODE_CHARGE)
		return -EBUSY;

	switch (behaviour) {
	case POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE:
		if (!IS_ENABLED(CONFIG_SAMSUNG_DIRECT_CHARGING))
			return -EINVAL;
		if (chg->direct_isolated)
			return 0;
		if (mode != S2MU106_MODE_CHARGE)
			return -EBUSY;
		return s2mu106_isolate_buck(chg);
	case POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE:
		if (chg->direct_isolated)
			return -EBUSY;
		if (mode != S2MU106_MODE_CHARGE)
			return 0;
		/* Stock CHARGING_OFF keeps the buck available to power the system. */
		mode = S2MU106_MODE_BUCK;
		break;
	case POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO:
		if (mode == S2MU106_MODE_CHARGE)
			return 0;
		ret = i2c_smbus_read_byte_data(client, S2MU106_STATUS3);
		if (ret < 0)
			return ret;
		if (!(ret & S2MU106_BAT_PRESENT))
			return -ENODEV;
		ret = s2mu106_charger_health(client);
		if (ret < 0)
			return ret;
		if (ret != POWER_SUPPLY_HEALTH_GOOD)
			return -EAGAIN;
		if (chg->direct_isolated) {
			ret = s2mu106_meter_read(chg, S2MU106_PM_VCHGIN, 5000);
			if (ret < 0)
				return ret;
			if (ret > S2MU106_OTG_MAX_UV)
				return -EBUSY;
			ret = s2mu106_update_bits(client, S2MU106_BUCK_SYNC, S2MU106_BUCK_SYNC_MODE,
						  chg->direct_sync);
			if (ret)
				return ret;
		}
		mode = S2MU106_MODE_CHARGE;
		break;
	default:
		return -EINVAL;
	}

	ret = s2mu106_update_bits(client, S2MU106_CTRL0, S2MU106_CTRL0_MODE, mode);
	if (!ret)
		WRITE_ONCE(chg->direct_isolated, false);
	return ret;
}

static int s2mu106_charger_set_property(struct power_supply *psy,
					enum power_supply_property prop,
					const union power_supply_propval *val)
{
	struct s2mu106_charger *chg = power_supply_get_drvdata(psy);
	unsigned int code;
	int ret;

	{
		guard(mutex)(&chg->otg_lock);

		if (chg->stopping)
			return -ESHUTDOWN;
		if (chg->otg_on || chg->restore_otg)
			return -EBUSY;
		switch (prop) {
		case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
			if (val->intval < 0)
				return -EINVAL;

			/* Round down to the negotiated input current. */
			code = max(val->intval - S2MU106_INPUT_MIN_UA, 0) / S2MU106_INPUT_STEP_UA;
			code = min_t(unsigned int, code, S2MU106_INPUT_MAX_CODE);
			ret = s2mu106_update_bits(chg->client, S2MU106_CTRL1,
						  S2MU106_INPUT_CURRENT,
						  FIELD_PREP(S2MU106_INPUT_CURRENT, code));
			break;
		case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
			ret = s2mu106_set_charge_behaviour(chg, val->intval);
			break;
		default:
			return -EINVAL;
		}
	}
	if (!ret)
		power_supply_changed(psy);
	return ret;
}

static int s2mu106_charger_property_is_writeable(struct power_supply *psy,
						enum power_supply_property prop)
{
	return prop == POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR;
}

static const enum power_supply_property s2mu106_charger_properties[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
};

static const struct power_supply_desc s2mu106_charger_desc = {
	.name = "s2mu106-charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) | BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) | BIT(POWER_SUPPLY_USB_TYPE_DCP),
	.properties = s2mu106_charger_properties,
	.num_properties = ARRAY_SIZE(s2mu106_charger_properties),
	.get_property = s2mu106_charger_get_property,
	.set_property = s2mu106_charger_set_property,
	.property_is_writeable = s2mu106_charger_property_is_writeable,
	.charge_behaviours = BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO) |
			     BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE) |
			     (IS_ENABLED(CONFIG_SAMSUNG_DIRECT_CHARGING) ?
			      BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE) : 0),
};

static void s2mu106_charger_poll(struct work_struct *work)
{
	struct s2mu106_charger *chg = container_of(work, struct s2mu106_charger, poll.work);
	enum power_supply_usb_type usb_type;
	bool changed = false;
	int input, charge, battery;
	unsigned long interval = S2MU106_POLL_INTERVAL;

	scoped_guard(mutex, &chg->otg_lock) {
		if (chg->stopping)
			return;
		if (!chg->otg_on && s2mu106_otg_off(chg))
			interval = msecs_to_jiffies(100);
	}
	input = i2c_smbus_read_byte_data(chg->client, S2MU106_STATUS0);
	charge = i2c_smbus_read_byte_data(chg->client, S2MU106_STATUS1);
	battery = i2c_smbus_read_byte_data(chg->client, S2MU106_STATUS3);
	if (input >= 0 && charge >= 0 && battery >= 0 &&
	    (input != chg->last_state[0] || charge != chg->last_state[1] ||
	     battery != chg->last_state[2])) {
		chg->last_state[0] = input;
		chg->last_state[1] = charge;
		chg->last_state[2] = battery;
		changed = true;
	}
	usb_type = s2mu106_muic_usb_type(chg->muic, !READ_ONCE(chg->otg_on) &&
					input >= 0 && s2mu106_chgin_online(input));
	if (usb_type != chg->last_usb_type) {
		chg->last_usb_type = usb_type;
		changed = true;
	}
	if (changed)
		power_supply_changed(chg->psy);
	queue_delayed_work(system_freezable_wq, &chg->poll, interval);
}

static int s2mu106_charger_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config config = { .fwnode = dev_fwnode(dev) };
	struct s2mu106_charger *chg;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA))
		return -EOPNOTSUPP;
	ret = i2c_smbus_read_byte_data(client, S2MU106_STATUS0);
	if (ret < 0)
		return dev_err_probe(dev, ret, "cannot read charger status\n");

	chg = devm_kzalloc(dev, sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;
	chg->client = client;
	ret = devm_mutex_init(dev, &chg->otg_lock);
	if (ret)
		return ret;
	chg->muic = devm_i2c_new_dummy_device(dev, client->adapter, S2MU106_MUIC_ADDRESS);
	if (IS_ERR(chg->muic)) {
		dev_warn(dev, "MUIC unavailable: %ld\n", PTR_ERR(chg->muic));
		chg->muic = NULL;
	} else {
		ret = s2mu106_meter_start(chg);
		if (ret)
			dev_warn(dev, "power meter unavailable: %d\n", ret);
	}
	config.drv_data = chg;
	chg->psy = devm_power_supply_register(dev, &s2mu106_charger_desc, &config);
	if (IS_ERR(chg->psy))
		return dev_err_probe(dev, PTR_ERR(chg->psy), "cannot register charger\n");
	ret = devm_add_action_or_reset(dev, s2mu106_otg_stop, chg);
	if (ret)
		return ret;
	ret = devm_delayed_work_autocancel(dev, &chg->poll, s2mu106_charger_poll);
	if (ret)
		return ret;
	ret = s2mu106_otg_register(chg);
	if (ret)
		return ret;
	i2c_set_clientdata(client, chg);
	queue_delayed_work(system_freezable_wq, &chg->poll, 0);
	return 0;
}

static void s2mu106_charger_shutdown(struct i2c_client *client)
{
	struct s2mu106_charger *chg = i2c_get_clientdata(client);

	s2mu106_otg_stop(chg);
	cancel_delayed_work_sync(&chg->poll);
}

static const struct of_device_id s2mu106_charger_of_match[] = {
	{ .compatible = "samsung,s2mu106-charger" },
	{ }
};
MODULE_DEVICE_TABLE(of, s2mu106_charger_of_match);

static struct i2c_driver s2mu106_charger_driver = {
	.driver = {
		.name = "s2mu106-charger",
		.of_match_table = s2mu106_charger_of_match,
	},
	.probe = s2mu106_charger_probe,
	.shutdown = s2mu106_charger_shutdown,
};
module_i2c_driver(s2mu106_charger_driver);

MODULE_DESCRIPTION("Samsung S2MU106 charger status driver");
MODULE_LICENSE("GPL");
