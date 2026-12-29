// SPDX-License-Identifier: GPL-2.0-only
/*
 * Silicon Mitus SM5714 switching charger driver
 *
 * The charger block keeps its registers across reboots (it is powered from
 * the battery), so whatever the previous kernel or bootloader programmed is
 * still active when this driver probes. By default the driver only reports
 * that state. Charging is managed only after userspace writes "auto" to
 * charge_behaviour or the driver is loaded with enable_charging=1; it then
 * programs the limits from the monitored-battery node, capped to what the
 * Samsung kernel uses for a USB port. The reported charger type comes from
 * the MUIC's BC1.2 detector. Control requires separate battery and charger
 * thermistors.
 *
 * Register layout, encodings and the enable sequence come from the Samsung
 * downstream driver (drivers/battery/charger/sm5714_charger).
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/leds.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/workqueue.h>

#define SM5714_CHG_REG_STATUS1		0x0d
#define SM5714_CHG_STATUS1_VBUSOVP	BIT(2)
#define SM5714_CHG_STATUS1_VBUSUVLO	BIT(1)
#define SM5714_CHG_STATUS1_VBUSPOK	BIT(0)
#define SM5714_CHG_REG_STATUS2		0x0e
#define SM5714_CHG_STATUS2_WDTMROFF	BIT(7)
#define SM5714_CHG_STATUS2_DONE		BIT(6)
#define SM5714_CHG_STATUS2_TOPOFF	BIT(5)
#define SM5714_CHG_STATUS2_CHGON	BIT(3)
#define SM5714_CHG_STATUS2_NOBAT	BIT(2)
#define SM5714_CHG_STATUS2_BATOVP	BIT(1)
#define SM5714_CHG_REG_STATUS3		0x0f
#define SM5714_CHG_STATUS3_FASTTMROFF	BIT(5)
#define SM5714_CHG_STATUS3_TRICKLETMROFF BIT(4)
#define SM5714_CHG_STATUS3_THEMSHDN	BIT(1)
#define SM5714_CHG_STATUS3_OTGFAIL	BIT(2)
#define SM5714_CHG_STATUS3_HEALTH	(SM5714_CHG_STATUS3_THEMSHDN | \
					 SM5714_CHG_STATUS3_FASTTMROFF | \
					 SM5714_CHG_STATUS3_TRICKLETMROFF)
#define SM5714_CHG_REG_CNTL1		0x13
#define SM5714_CHG_CNTL1_AICLEN_VBUS	BIT(6)
#define SM5714_CHG_CNTL1_ENQ4FET	BIT(3)
#define SM5714_CHG_REG_CNTL2		0x14
#define SM5714_CHG_CNTL2_OP_MODE	GENMASK(3, 0)
#define SM5714_CHG_OP_MODE_SUSPEND	0x0
#define SM5714_CHG_OP_MODE_CHG_ON_VBUS	0x5
#define SM5714_CHG_OP_MODE_USB_OTG	0x7
#define SM5714_CHG_OP_MODE_FLASH_BOOST	0x8
#define SM5714_CHG_REG_VBUSCNTL		0x15
#define SM5714_CHG_VBUSCNTL_LIMIT	GENMASK(6, 0)
#define SM5714_CHG_REG_CHGCNTL2		0x18	/* fast charge current */
#define SM5714_CHG_REG_CHGCNTL4		0x1a
#define SM5714_CHG_CHGCNTL4_AUTOSTOP	BIT(6)
#define SM5714_CHG_CHGCNTL4_BATREG	GENMASK(5, 0)
#define SM5714_CHG_REG_CHGCNTL5		0x1b
#define SM5714_CHG_CHGCNTL5_TOPOFF	GENMASK(4, 0)
#define SM5714_CHG_REG_CHGCNTL7		0x1d
#define SM5714_CHG_CHGCNTL7_TOPOFF_TMR	GENMASK(4, 3)
#define SM5714_CHG_TOPOFF_TMR_45MIN	0x3
#define SM5714_CHG_REG_WDTCNTL		0x22
#define SM5714_CHG_WDTCNTL_CLEAR	BIT(6)
#define SM5714_CHG_WDTCNTL_KICK		BIT(3)
#define SM5714_CHG_WDTCNTL_TMR		GENMASK(2, 1)
#define SM5714_CHG_WDT_90S		0x2
#define SM5714_CHG_WDTCNTL_EN		BIT(0)
#define SM5714_CHG_REG_BSTCNTL1		0x23
#define SM5714_CHG_BSTCNTL1_OTG_CURRENT	GENMASK(7, 6)
#define SM5714_CHG_BSTCNTL1_VOUT		GENMASK(3, 0)
#define SM5714_CHG_BST_900MA		0x1
#define SM5714_CHG_BST_5100MV		0x6
#define SM5714_CHG_REG_FACTORY1		0x25
#define SM5714_CHG_FACTORY1_BYPASS	BIT(0)
#define SM5714_CHG_REG_FLEDCNTL1		0x41
#define SM5714_CHG_FLED_MODE		GENMASK(1, 0)
#define SM5714_CHG_FLED_MODE_PINS	0x3
#define SM5714_CHG_REG_FLEDCNTL2		0x42
#define SM5714_CHG_TORCH_CURRENT		GENMASK(6, 4)
#define SM5714_CHG_REG_CHGCNTL11	0x46
#define SM5714_CHG_CHGCNTL11_AICL_TH	GENMASK(7, 6)
#define SM5714_CHG_AICL_TH_4500MV	0x2
#define SM5714_CHG_REG_DEVICEID		0x50
#define SM5714_CHG_DEVICEID_VENDOR	GENMASK(2, 0)

#define SM5714_MUIC_ADDRESS		0x25
#define SM5714_MUIC_DEVICEID		0x00
#define SM5714_MUIC_INT2		0x02
#define SM5714_MUIC_VBUS_UPDATE		BIT(2)
#define SM5714_MUIC_INTMASK2		0x04
#define SM5714_MUIC_CNTL		0x05
#define SM5714_MUIC_CNTL_BC12OFF		BIT(1)
#define SM5714_MUIC_MANUAL_SW		0x06
#define SM5714_MUIC_SW_MANUAL		BIT(7)
#define SM5714_MUIC_SW_PATH		GENMASK(5, 0)
#define SM5714_MUIC_SW_USB		0x09
#define SM5714_MUIC_DEVICETYPE1		0x07
#define SM5714_MUIC_TYPE1_LO_TA		BIT(7)
#define SM5714_MUIC_TYPE1_QC		BIT(6)
#define SM5714_MUIC_TYPE1_AFC		BIT(5)
#define SM5714_MUIC_TYPE1_U200		BIT(4)
#define SM5714_MUIC_TYPE1_CDP		BIT(3)
#define SM5714_MUIC_TYPE1_DCP		BIT(2)
#define SM5714_MUIC_TYPE1_SDP		BIT(1)
#define SM5714_MUIC_TYPE2_JIG_MASK	(BIT(7) | GENMASK(3, 0))
#define SM5714_MUIC_AFC_CNTL		0x09
#define SM5714_MUIC_AFC_VBUS_READ	BIT(3)
#define SM5714_MUIC_VBUS_VOLTAGE		0x0c
#define SM5714_MUIC_VBUS_STATUS		0x3b
#define SM5714_MUIC_VBUS_PRESENT	BIT(2)
#define SM5714_OTG_SETTLE_MS		1000
#define SM5714_TORCH_MIN_UA		50000
#define SM5714_TORCH_STEP_UA		25000
#define SM5714_TORCH_MAX_UA		225000
#define SM5714_TORCH_MAX_VBUS_MV		5500
#define SM5714_TORCH_POLL_MS		1000

/*
 * Limits for a USB port (SEC_BATTERY_CABLE_USB, cable-info current_group_12
 * in the stock DT: input 475 mA, charge 550 mA). These limits apply to
 * every input type until the Type-C charging policy is supported.
 */
#define SM5714_CHG_USB_INPUT_MA		475
#define SM5714_CHG_USB_CHARGE_UA	550000
/* Samsung shutdown/cable-removal input limit */
#define SM5714_CHG_DEFAULT_INPUT_MA	500
/* Highest float voltage in the stock DT (battery,chg_float_voltage) */
#define SM5714_CHG_FLOAT_MAX_UV		4420000

/*
 * Charging is allowed while the battery thermistor stays within the
 * band where the stock kernel allows at least 550 mA and the full float
 * voltage (wire_cool3_cool2_thresh = 5.0 C, wire_normal_warm_thresh =
 * 42.0 C), with 2 C of hysteresis. Values in tenths of a degree.
 */
#define SM5714_CHG_TEMP_MIN		50
#define SM5714_CHG_TEMP_MAX		420
#define SM5714_CHG_TEMP_HYST		20
/* The lower of the A52s and M52 stock charger recovery thresholds. */
#define SM5714_CHG_TEMP_CHARGER_MAX	480

/* Samsung polls every 10 s while charging; the watchdog is 90 s */
#define SM5714_CHG_POLL_MS		10000

static bool enable_charging;
module_param(enable_charging, bool, 0444);
MODULE_PARM_DESC(enable_charging,
		 "Manage charging from probe (default: report only until charge_behaviour is written)");

struct sm5714_chg {
	struct device *dev;
	struct regmap *regmap;
	struct regmap *muic;
	struct power_supply *psy;
	struct iio_channel *battery_temp;
	struct iio_channel *charger_temp;
	struct delayed_work poll_work;
	struct mutex lock;
	struct led_classdev torch;
	struct gpio_desc *torch_gpio;
	unsigned int torch_step;
	u8 torch_saved_mode;
	u8 torch_saved_boost;
	bool torch_restore;
	bool stopping;
	bool ready;
	bool port_monitored;
	bool buck_suspended;
	bool direct_isolated;
	int port_health;

	/* Limits from monitored-battery, 0 if none */
	int float_uv;
	int charge_ua;
	int term_ua;
	int input_limit_ma;

	bool managed;		/* driver controls charging */
	bool behaviour_auto;	/* charge when possible (if managed) */
	bool charging;		/* driver has enabled charging */
	bool resync;		/* reprogram on the next poll */
	bool temp_ok;
	bool otg;
	bool otg_restore;
	bool otg_stopping;
	unsigned long otg_settled;
	unsigned int boot_mode;
	unsigned int boot_boost;
	unsigned int boot_muic_cntl;
	unsigned int boot_muic_sw;
	u8 last_status1;
	u8 last_status2;
	u8 last_health_flags;
	enum power_supply_usb_type last_usb_type;
};

static const struct regmap_config sm5714_chg_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0xff,
};

/* Encodings from the downstream chg_set_*() helpers */
static unsigned int sm5714_chg_batreg_encode(int mv)
{
	if (mv <= 3700)
		return 0x0;
	if (mv < 3900)
		return (mv - 3700) / 50;
	if (mv < 4050)
		return (mv - 3900) / 100 + 4;
	return (mv - 4050) / 10 + 6;	/* caller caps to 4420 mV */
}

static int sm5714_chg_batreg_decode(unsigned int reg)
{
	if (reg <= 0x3)
		return 3700 + reg * 50;
	if (reg <= 0x5)
		return 3900 + (reg - 0x4) * 100;
	return 4050 + (reg - 0x6) * 10;
}

static unsigned int sm5714_chg_fcc_encode(int ua)
{
	if (ua < 109375)
		return 0x07;
	if (ua > 3500000)
		return 0xe0;
	return 7 + (ua - 109375) / 15625;
}

static int sm5714_chg_fcc_decode(unsigned int reg)
{
	if (reg <= 0x07)
		return 109375;
	if (reg >= 0xe0)
		return 3500000;
	return 109375 + (reg - 7) * 15625;
}

static unsigned int sm5714_chg_topoff_encode(int ma)
{
	if (ma < 100)
		return 0x0;
	if (ma < 800)
		return (ma - 100) / 25;
	return 0x1c;
}

static int sm5714_chg_topoff_decode(unsigned int reg)
{
	if (reg >= 0x1c)
		return 800;
	return 100 + reg * 25;
}

static unsigned int sm5714_chg_vbus_limit_encode(int ma)
{
	if (ma < 100)
		return 0x0;
	return (ma - 100) / 25;
}

static int sm5714_chg_set_input_limit(struct sm5714_chg *chg, int ma)
{
	unsigned int factory;
	int ret;

	ret = regmap_read(chg->regmap, SM5714_CHG_REG_FACTORY1, &factory);
	if (ret)
		return ret;
	if (factory & SM5714_CHG_FACTORY1_BYPASS)
		return -EBUSY;

	return regmap_update_bits(chg->regmap, SM5714_CHG_REG_VBUSCNTL,
				 SM5714_CHG_VBUSCNTL_LIMIT,
				 FIELD_PREP(SM5714_CHG_VBUSCNTL_LIMIT,
					    sm5714_chg_vbus_limit_encode(ma)));
}

static int sm5714_chg_read(struct sm5714_chg *chg, unsigned int reg, u8 *val)
{
	unsigned int v;
	int ret;

	ret = regmap_read(chg->regmap, reg, &v);
	if (ret)
		return ret;

	*val = v;

	return 0;
}

/* Report VBUS from the connected source, excluding our own OTG output. */
static bool sm5714_chg_has_input(struct sm5714_chg *chg, u8 status)
{
	return !chg->otg_restore &&
	       (!chg->otg_settled || time_after_eq(jiffies, chg->otg_settled)) &&
	       (status & SM5714_CHG_STATUS1_VBUSPOK);
}

static int sm5714_chg_get_status(struct sm5714_chg *chg, int *status)
{
	u8 st1, st2;
	int ret;

	ret = sm5714_chg_read(chg, SM5714_CHG_REG_STATUS1, &st1);
	if (ret)
		return ret;

	ret = sm5714_chg_read(chg, SM5714_CHG_REG_STATUS2, &st2);
	if (ret)
		return ret;

	/* Same decision order as the downstream psy_chg_get_status() */
	if (st2 & SM5714_CHG_STATUS2_TOPOFF)
		*status = POWER_SUPPLY_STATUS_FULL;
	else if (st2 & SM5714_CHG_STATUS2_CHGON)
		*status = POWER_SUPPLY_STATUS_CHARGING;
	else if (sm5714_chg_has_input(chg, st1))
		*status = POWER_SUPPLY_STATUS_NOT_CHARGING;
	else
		*status = POWER_SUPPLY_STATUS_DISCHARGING;

	return 0;
}

static int sm5714_chg_get_health(struct sm5714_chg *chg, int *health)
{
	u8 st1, st2, st3;
	int ret;

	ret = sm5714_chg_read(chg, SM5714_CHG_REG_STATUS1, &st1);
	if (!ret)
		ret = sm5714_chg_read(chg, SM5714_CHG_REG_STATUS2, &st2);
	if (!ret)
		ret = sm5714_chg_read(chg, SM5714_CHG_REG_STATUS3, &st3);
	if (ret)
		return ret;

	if (st3 & SM5714_CHG_STATUS3_THEMSHDN)
		*health = POWER_SUPPLY_HEALTH_OVERHEAT;
	else if ((st1 & SM5714_CHG_STATUS1_VBUSOVP) ||
		 (st2 & SM5714_CHG_STATUS2_BATOVP))
		*health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	else if (st3 & (SM5714_CHG_STATUS3_FASTTMROFF |
			SM5714_CHG_STATUS3_TRICKLETMROFF))
		*health = POWER_SUPPLY_HEALTH_SAFETY_TIMER_EXPIRE;
	else if (st2 & SM5714_CHG_STATUS2_WDTMROFF)
		*health = POWER_SUPPLY_HEALTH_WATCHDOG_TIMER_EXPIRE;
	else
		*health = chg->port_health;

	return 0;
}

static int sm5714_chg_get_charge_type(struct sm5714_chg *chg, int *type)
{
	u8 st2;
	int ret;

	ret = sm5714_chg_read(chg, SM5714_CHG_REG_STATUS2, &st2);
	if (ret)
		return ret;

	if (st2 & SM5714_CHG_STATUS2_TOPOFF)
		*type = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
	else if (st2 & SM5714_CHG_STATUS2_CHGON)
		*type = POWER_SUPPLY_CHARGE_TYPE_FAST;
	else
		*type = POWER_SUPPLY_CHARGE_TYPE_NONE;

	return 0;
}

static int sm5714_chg_get_field(struct sm5714_chg *chg, unsigned int reg,
				u8 mask, u8 *val)
{
	u8 v;
	int ret;

	ret = sm5714_chg_read(chg, reg, &v);
	if (ret)
		return ret;

	*val = (v & mask) >> __ffs(mask);

	return 0;
}

/* Called with chg->lock held */
static int sm5714_chg_enable(struct sm5714_chg *chg)
{
	struct regmap *map = chg->regmap;
	u8 mode, st2;
	int ret;

	ret = sm5714_chg_get_field(chg, SM5714_CHG_REG_CNTL2,
				   SM5714_CHG_CNTL2_OP_MODE, &mode);
	if (ret)
		return ret;

	/* Leave OTG and flash boost alone */
	if (mode != SM5714_CHG_OP_MODE_CHG_ON_VBUS &&
	    mode != SM5714_CHG_OP_MODE_SUSPEND) {
		dev_warn(chg->dev, "operating mode %u, not charging\n", mode);
		return -EBUSY;
	}

	/* sm5714_chg_init(): AICL at 4.5 V */
	ret = regmap_update_bits(map, SM5714_CHG_REG_CHGCNTL11,
				 SM5714_CHG_CHGCNTL11_AICL_TH,
				 FIELD_PREP(SM5714_CHG_CHGCNTL11_AICL_TH,
					    SM5714_CHG_AICL_TH_4500MV));
	if (ret)
		return ret;

	ret = regmap_set_bits(map, SM5714_CHG_REG_CNTL1,
			      SM5714_CHG_CNTL1_AICLEN_VBUS);
	if (ret)
		return ret;

	/* Float voltage, auto-stop after top-off */
	ret = regmap_update_bits(map, SM5714_CHG_REG_CHGCNTL4,
				 SM5714_CHG_CHGCNTL4_AUTOSTOP |
				 SM5714_CHG_CHGCNTL4_BATREG,
				 SM5714_CHG_CHGCNTL4_AUTOSTOP |
				 FIELD_PREP(SM5714_CHG_CHGCNTL4_BATREG,
					    sm5714_chg_batreg_encode(chg->float_uv / 1000)));
	if (ret)
		return ret;

	/* Termination current and 45 minute top-off timer */
	ret = regmap_update_bits(map, SM5714_CHG_REG_CHGCNTL5,
				 SM5714_CHG_CHGCNTL5_TOPOFF,
				 FIELD_PREP(SM5714_CHG_CHGCNTL5_TOPOFF,
					    sm5714_chg_topoff_encode(chg->term_ua / 1000)));
	if (ret)
		return ret;

	ret = regmap_update_bits(map, SM5714_CHG_REG_CHGCNTL7,
				 SM5714_CHG_CHGCNTL7_TOPOFF_TMR,
				 FIELD_PREP(SM5714_CHG_CHGCNTL7_TOPOFF_TMR,
					    SM5714_CHG_TOPOFF_TMR_45MIN));
	if (ret)
		return ret;

	/* Fast charge current, then input current limit */
	ret = regmap_write(map, SM5714_CHG_REG_CHGCNTL2,
			   sm5714_chg_fcc_encode(chg->charge_ua));
	if (ret)
		return ret;

	ret = sm5714_chg_set_input_limit(chg, chg->input_limit_ma);
	if (ret)
		return ret;

	/* Buck on (the stock op-mode table default) */
	if (mode == SM5714_CHG_OP_MODE_SUSPEND) {
		ret = regmap_update_bits(map, SM5714_CHG_REG_CNTL2,
					 SM5714_CHG_CNTL2_OP_MODE,
					 SM5714_CHG_OP_MODE_CHG_ON_VBUS);
		if (ret)
			return ret;
		/* Buck start-up time, as in sm5714_chg_buck_control() */
		usleep_range(10000, 11000);
	}

	/* sm5714_chg_charging(): re-arm an expired watchdog */
	ret = sm5714_chg_read(chg, SM5714_CHG_REG_STATUS2, &st2);
	if (ret)
		return ret;

	if (st2 & SM5714_CHG_STATUS2_WDTMROFF) {
		ret = regmap_write_bits(map, SM5714_CHG_REG_WDTCNTL,
					SM5714_CHG_WDTCNTL_CLEAR,
					SM5714_CHG_WDTCNTL_CLEAR);
		if (ret)
			return ret;
	}

	ret = regmap_update_bits(map, SM5714_CHG_REG_WDTCNTL,
				 SM5714_CHG_WDTCNTL_TMR,
				 FIELD_PREP(SM5714_CHG_WDTCNTL_TMR,
					    SM5714_CHG_WDT_90S));
	if (ret)
		return ret;

	ret = regmap_set_bits(map, SM5714_CHG_REG_CNTL1,
			      SM5714_CHG_CNTL1_ENQ4FET);
	if (ret)
		return ret;

	ret = regmap_write_bits(map, SM5714_CHG_REG_WDTCNTL,
				SM5714_CHG_WDTCNTL_EN | SM5714_CHG_WDTCNTL_KICK,
				SM5714_CHG_WDTCNTL_EN | SM5714_CHG_WDTCNTL_KICK);
	if (ret)
		return ret;

	dev_info(chg->dev, "charging enabled: %d mV, %d mA, input %d mA, term %d mA\n",
		 chg->float_uv / 1000, chg->charge_ua / 1000,
		 chg->input_limit_ma, chg->term_ua / 1000);

	return 0;
}

/* Called with chg->lock held */
static int sm5714_chg_disable(struct sm5714_chg *chg)
{
	int ret;

	/* sm5714_chg_charging(0): ENQ4FET off, watchdog off */
	ret = regmap_clear_bits(chg->regmap, SM5714_CHG_REG_CNTL1,
				SM5714_CHG_CNTL1_ENQ4FET);
	if (ret)
		return ret;

	ret = regmap_clear_bits(chg->regmap, SM5714_CHG_REG_WDTCNTL,
				SM5714_CHG_WDTCNTL_EN);
	if (ret)
		return ret;

	dev_info(chg->dev, "charging disabled\n");

	return 0;
}

/* Start a fresh VBUS conversion without changing the active AFC contract. */
static int sm5714_muic_vbus_mv(struct sm5714_chg *chg)
{
	struct regmap *map = chg->muic;
	unsigned int mask, irq, voltage = 0;
	int ret, stop, restore;

	ret = regmap_read(map, SM5714_MUIC_INTMASK2, &mask);
	if (ret)
		return ret;
	ret = regmap_set_bits(map, SM5714_MUIC_INTMASK2, SM5714_MUIC_VBUS_UPDATE);
	if (!ret)
		ret = regmap_clear_bits(map, SM5714_MUIC_AFC_CNTL, SM5714_MUIC_AFC_VBUS_READ);
	if (!ret)
		ret = regmap_read(map, SM5714_MUIC_INT2, &irq);
	if (!ret)
		ret = regmap_set_bits(map, SM5714_MUIC_AFC_CNTL, SM5714_MUIC_AFC_VBUS_READ);
	if (!ret)
		ret = regmap_read_poll_timeout(map, SM5714_MUIC_INT2, irq,
					       irq & SM5714_MUIC_VBUS_UPDATE, 5000, 25000);
	if (!ret)
		ret = regmap_read(map, SM5714_MUIC_VBUS_VOLTAGE, &voltage);

	stop = regmap_clear_bits(map, SM5714_MUIC_AFC_CNTL, SM5714_MUIC_AFC_VBUS_READ);
	restore = regmap_write(map, SM5714_MUIC_INTMASK2, mask);
	return ret ?: stop ?: restore ?: (int)voltage * 100;
}

/* Caller holds chg->lock. Restore the state from before flash boost. */
static int sm5714_torch_restore(struct sm5714_chg *chg)
{
	int ret;

	if (!chg->torch_restore)
		return 0;

	ret = regmap_update_bits(chg->regmap, SM5714_CHG_REG_CNTL2,
				 SM5714_CHG_CNTL2_OP_MODE, chg->torch_saved_mode);
	if (!ret)
		ret = regmap_update_bits(chg->regmap, SM5714_CHG_REG_BSTCNTL1,
					 SM5714_CHG_BSTCNTL1_VOUT, chg->torch_saved_boost);
	if (!ret)
		chg->torch_restore = false;
	return ret;
}

static int sm5714_torch_off(struct sm5714_chg *chg)
{
	int ret, restore;

	if (!chg->torch_gpio)
		return 0;

	gpiod_set_value_cansleep(chg->torch_gpio, 0);
	chg->torch_step = 0;
	ret = regmap_clear_bits(chg->regmap, SM5714_CHG_REG_FLEDCNTL1, SM5714_CHG_FLED_MODE);
	restore = sm5714_torch_restore(chg);
	return ret ?: restore;
}

static int sm5714_torch_prepare(struct sm5714_chg *chg, bool vbus)
{
	int ret, mv;
	u8 mode;

	if (vbus) {
		mv = sm5714_muic_vbus_mv(chg);
		if (mv < 0)
			return mv;
		if (!mv || mv > SM5714_TORCH_MAX_VBUS_MV)
			return -ERANGE;
		return sm5714_torch_restore(chg);
	}

	if (chg->torch_restore)
		return 0;

	ret = sm5714_chg_get_field(chg, SM5714_CHG_REG_CNTL2, SM5714_CHG_CNTL2_OP_MODE, &mode);
	if (ret)
		return ret;
	if (mode != SM5714_CHG_OP_MODE_CHG_ON_VBUS && mode != SM5714_CHG_OP_MODE_SUSPEND)
		return -EBUSY;
	chg->torch_saved_mode = mode;
	ret = sm5714_chg_get_field(chg, SM5714_CHG_REG_BSTCNTL1,
				   SM5714_CHG_BSTCNTL1_VOUT, &chg->torch_saved_boost);
	if (ret)
		return ret;

	chg->torch_restore = true;
	ret = regmap_update_bits(chg->regmap, SM5714_CHG_REG_BSTCNTL1,
				 SM5714_CHG_BSTCNTL1_VOUT, SM5714_CHG_BST_5100MV);
	if (!ret)
		ret = regmap_update_bits(chg->regmap, SM5714_CHG_REG_CNTL2,
					 SM5714_CHG_CNTL2_OP_MODE, SM5714_CHG_OP_MODE_USB_OTG);
	if (ret)
		return ret;

	/* The stock FLED driver starts the boost in OTG mode for 2 ms. */
	usleep_range(2000, 3000);
	return regmap_update_bits(chg->regmap, SM5714_CHG_REG_CNTL2,
				  SM5714_CHG_CNTL2_OP_MODE, SM5714_CHG_OP_MODE_FLASH_BOOST);
}

static int sm5714_torch_apply(struct sm5714_chg *chg, unsigned int step, bool vbus)
{
	unsigned int mode, attempt;
	int ret;

	ret = regmap_update_bits(chg->regmap, SM5714_CHG_REG_FLEDCNTL2,
				 SM5714_CHG_TORCH_CURRENT,
				 FIELD_PREP(SM5714_CHG_TORCH_CURRENT, step - 1));
	if (ret)
		return ret;

	ret = sm5714_torch_prepare(chg, vbus);
	if (ret)
		return ret;

	/* The chip sometimes needs another mode write after a current change. */
	for (attempt = 0; attempt < 3; attempt++) {
		gpiod_set_value_cansleep(chg->torch_gpio, 0);
		usleep_range(2000, 3000);
		ret = regmap_write_bits(chg->regmap, SM5714_CHG_REG_FLEDCNTL1,
					SM5714_CHG_FLED_MODE, SM5714_CHG_FLED_MODE_PINS);
		if (ret)
			return ret;
		gpiod_set_value_cansleep(chg->torch_gpio, 1);
		usleep_range(5000, 6000);
		ret = regmap_read(chg->regmap, SM5714_CHG_REG_FLEDCNTL1, &mode);
		if (ret)
			return ret;
		if (FIELD_GET(SM5714_CHG_FLED_MODE, mode) == SM5714_CHG_FLED_MODE_PINS) {
			chg->torch_step = step;
			return 0;
		}
	}
	return -EIO;
}

static int sm5714_torch_set(struct led_classdev *led, enum led_brightness step)
{
	struct sm5714_chg *chg = container_of(led, struct sm5714_chg, torch);
	u8 status;
	int ret;

	guard(mutex)(&chg->lock);
	if (!step)
		return sm5714_torch_off(chg);
	if (chg->stopping || chg->port_health != POWER_SUPPLY_HEALTH_GOOD ||
	    chg->buck_suspended || chg->direct_isolated || chg->otg_restore || chg->otg_settled ||
	    (chg->torch_restore && !chg->torch_step))
		return -EBUSY;

	ret = sm5714_chg_read(chg, SM5714_CHG_REG_STATUS1, &status);
	if (!ret)
		ret = status & SM5714_CHG_STATUS1_VBUSOVP ? -ERANGE :
		      sm5714_torch_apply(chg, step, sm5714_chg_has_input(chg, status));
	if (ret)
		sm5714_torch_off(chg);
	if (!ret || chg->torch_restore)
		mod_delayed_work(system_wq, &chg->poll_work,
				 msecs_to_jiffies(SM5714_TORCH_POLL_MS));
	return ret;
}

static enum led_brightness sm5714_torch_get(struct led_classdev *led)
{
	struct sm5714_chg *chg = container_of(led, struct sm5714_chg, torch);

	guard(mutex)(&chg->lock);
	return chg->torch_step;
}

/* Caller holds chg->lock. Switch off the boost before restoring the USB path. */
static int sm5714_otg_off(struct sm5714_chg *chg)
{
	int ret;

	if (!chg->otg_restore)
		return 0;

	chg->otg_stopping = true;
	ret = regmap_update_bits(chg->regmap, SM5714_CHG_REG_CNTL2,
				 SM5714_CHG_CNTL2_OP_MODE, chg->boot_mode);
	if (ret)
		return ret;
	if (chg->otg) {
		chg->otg = false;
		chg->otg_settled = jiffies + msecs_to_jiffies(SM5714_OTG_SETTLE_MS);
	}

	ret = regmap_write(chg->regmap, SM5714_CHG_REG_BSTCNTL1, chg->boot_boost);
	if (!ret)
		ret = regmap_write(chg->muic, SM5714_MUIC_MANUAL_SW, chg->boot_muic_sw);
	if (!ret)
		ret = regmap_write(chg->muic, SM5714_MUIC_CNTL, chg->boot_muic_cntl);
	if (!ret) {
		chg->otg_restore = false;
		chg->otg_stopping = false;
	}
	return ret;
}

static int sm5714_chg_port_health(struct sm5714_chg *chg)
{
	union power_supply_propval val;
	int ret;

	if (!chg->port_monitored)
		return POWER_SUPPLY_HEALTH_GOOD;
	ret = power_supply_get_property_from_supplier(chg->psy,
						      POWER_SUPPLY_PROP_HEALTH, &val);
	return ret ? POWER_SUPPLY_HEALTH_UNKNOWN : val.intval;
}

static int sm5714_otg_enable(struct regulator_dev *rdev)
{
	struct sm5714_chg *chg = rdev_get_drvdata(rdev);
	unsigned int boost, status;
	int ret;

	guard(mutex)(&chg->lock);
	if (chg->otg_restore || chg->torch_step || chg->torch_restore || chg->stopping ||
	    chg->direct_isolated ||
	    sm5714_chg_port_health(chg) != POWER_SUPPLY_HEALTH_GOOD)
		return -EBUSY;
	ret = regmap_read(chg->regmap, SM5714_CHG_REG_STATUS1, &status);
	if (ret)
		return ret;
	if (status & SM5714_CHG_STATUS1_VBUSPOK)
		return -EBUSY;
	ret = regmap_read(chg->regmap, SM5714_CHG_REG_CNTL2, &chg->boot_mode);
	if (ret)
		return ret;
	chg->boot_mode &= SM5714_CHG_CNTL2_OP_MODE;
	if (chg->boot_mode != SM5714_CHG_OP_MODE_CHG_ON_VBUS &&
	    chg->boot_mode != SM5714_CHG_OP_MODE_SUSPEND)
		return -EBUSY;

	ret = regmap_read(chg->regmap, SM5714_CHG_REG_BSTCNTL1, &chg->boot_boost);
	if (!ret)
		ret = regmap_read(chg->muic, SM5714_MUIC_CNTL, &chg->boot_muic_cntl);
	if (!ret)
		ret = regmap_read(chg->muic, SM5714_MUIC_MANUAL_SW, &chg->boot_muic_sw);
	if (ret)
		return ret;

	if (chg->managed) {
		ret = sm5714_chg_disable(chg);
		if (ret)
			return ret;
		chg->charging = false;
	}

	chg->otg_restore = true;
	boost = FIELD_PREP(SM5714_CHG_BSTCNTL1_OTG_CURRENT, SM5714_CHG_BST_900MA) |
		FIELD_PREP(SM5714_CHG_BSTCNTL1_VOUT, SM5714_CHG_BST_5100MV);
	ret = regmap_set_bits(chg->muic, SM5714_MUIC_CNTL, SM5714_MUIC_CNTL_BC12OFF);
	if (!ret)
		ret = regmap_update_bits(chg->muic, SM5714_MUIC_MANUAL_SW,
					 SM5714_MUIC_SW_MANUAL | SM5714_MUIC_SW_PATH,
					 SM5714_MUIC_SW_MANUAL | SM5714_MUIC_SW_USB);
	if (!ret)
		ret = regmap_update_bits(chg->regmap, SM5714_CHG_REG_BSTCNTL1,
					 SM5714_CHG_BSTCNTL1_OTG_CURRENT | SM5714_CHG_BSTCNTL1_VOUT,
					 boost);
	if (!ret)
		ret = regmap_update_bits(chg->regmap, SM5714_CHG_REG_CNTL2,
					 SM5714_CHG_CNTL2_OP_MODE, SM5714_CHG_OP_MODE_USB_OTG);
	if (ret) {
		sm5714_otg_off(chg);
		return ret;
	}
	chg->otg = true;
	mod_delayed_work(system_wq, &chg->poll_work, 0);
	return 0;
}

static int sm5714_otg_disable(struct regulator_dev *rdev)
{
	struct sm5714_chg *chg = rdev_get_drvdata(rdev);
	int ret;

	guard(mutex)(&chg->lock);
	ret = sm5714_otg_off(chg);
	mod_delayed_work(system_wq, &chg->poll_work, msecs_to_jiffies(SM5714_OTG_SETTLE_MS));
	return ret;
}

static int sm5714_otg_is_enabled(struct regulator_dev *rdev)
{
	struct sm5714_chg *chg = rdev_get_drvdata(rdev);

	guard(mutex)(&chg->lock);
	return chg->otg;
}

static const struct regulator_ops sm5714_otg_ops = {
	.enable = sm5714_otg_enable,
	.disable = sm5714_otg_disable,
	.is_enabled = sm5714_otg_is_enabled,
};

static const struct regulator_desc sm5714_otg_desc = {
	.name = "usb-otg-vbus",
	.of_match = "usb-otg-vbus",
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &sm5714_otg_ops,
	.fixed_uV = 5100000,
	.n_voltages = 1,
	.enable_time = 5000,
};

static int sm5714_muic_init(struct sm5714_chg *chg, struct i2c_client *client)
{
	struct regmap *map;
	struct i2c_client *muic;
	unsigned int id;
	int ret;

	muic = devm_i2c_new_dummy_device(chg->dev, client->adapter, SM5714_MUIC_ADDRESS);
	if (IS_ERR(muic))
		return PTR_ERR(muic);
	map = devm_regmap_init_i2c(muic, &sm5714_chg_regmap_config);
	if (IS_ERR(map))
		return PTR_ERR(map);
	ret = regmap_read(map, SM5714_MUIC_DEVICEID, &id);
	if (ret)
		return ret;
	if (id != 0x01)
		return -ENODEV;

	chg->muic = map;
	return 0;
}

static enum power_supply_usb_type sm5714_muic_usb_type(struct sm5714_chg *chg, bool vbus)
{
	struct regmap *map = chg->muic;
	unsigned int status, ctrl;
	u8 types[2];

	if (!map || !vbus ||
	    regmap_read(map, SM5714_MUIC_CNTL, &ctrl) ||
	    (ctrl & SM5714_MUIC_CNTL_BC12OFF) ||
	    regmap_read(map, SM5714_MUIC_VBUS_STATUS, &status) ||
	    !(status & SM5714_MUIC_VBUS_PRESENT) ||
	    regmap_bulk_read(map, SM5714_MUIC_DEVICETYPE1, types, sizeof(types)))
		return POWER_SUPPLY_USB_TYPE_UNKNOWN;

	/* Use only BC1.2 port types; the stock driver handles the jigs separately. */
	if ((types[1] & SM5714_MUIC_TYPE2_JIG_MASK) ||
	    (types[0] & (SM5714_MUIC_TYPE1_LO_TA | SM5714_MUIC_TYPE1_U200)))
		return POWER_SUPPLY_USB_TYPE_UNKNOWN;
	if (types[0] & SM5714_MUIC_TYPE1_CDP)
		return POWER_SUPPLY_USB_TYPE_CDP;
	if (types[0] & (SM5714_MUIC_TYPE1_DCP | SM5714_MUIC_TYPE1_AFC | SM5714_MUIC_TYPE1_QC))
		return POWER_SUPPLY_USB_TYPE_DCP;
	if (types[0] & SM5714_MUIC_TYPE1_SDP)
		return POWER_SUPPLY_USB_TYPE_SDP;

	return POWER_SUPPLY_USB_TYPE_UNKNOWN;
}

static int sm5714_otg_register(struct sm5714_chg *chg, struct i2c_client *client)
{
	struct regulator_config cfg = { .dev = chg->dev, .driver_data = chg };
	struct device_node *node;
	struct regulator_dev *rdev;

	if (!chg->muic)
		return 0;
	node = of_get_available_child_by_name(client->dev.of_node, "usb-otg-vbus");
	if (!node)
		return 0;
	of_node_put(node);

	rdev = devm_regulator_register(chg->dev, &sm5714_otg_desc, &cfg);
	return PTR_ERR_OR_ZERO(rdev);
}

static int sm5714_torch_register(struct sm5714_chg *chg)
{
	struct fwnode_handle *node __free(fwnode_handle) = NULL;
	struct led_init_data init = {};
	struct gpio_desc *flash, *torch;
	u32 max_ua;
	int ret;

	if (!IS_REACHABLE(CONFIG_LEDS_CLASS) || !chg->muic)
		return 0;
	node = device_get_named_child_node(chg->dev, "led");
	if (!node || !fwnode_device_is_available(node))
		return 0;

	ret = fwnode_property_read_u32(node, "led-max-microamp", &max_ua);
	if (ret || max_ua < SM5714_TORCH_MIN_UA || max_ua > SM5714_TORCH_MAX_UA)
		return ret ?: -EINVAL;

	flash = devm_fwnode_gpiod_get(chg->dev, node, "flash", GPIOD_OUT_LOW, "flash-en");
	if (IS_ERR(flash))
		return PTR_ERR(flash);
	torch = devm_fwnode_gpiod_get(chg->dev, node, "torch", GPIOD_OUT_LOW, "torch-en");
	if (IS_ERR(torch))
		return PTR_ERR(torch);
	chg->torch_gpio = torch;
	ret = sm5714_torch_off(chg);
	if (ret)
		return ret;

	chg->torch.flags = LED_CORE_SUSPENDRESUME;
	chg->torch.max_brightness = (max_ua - SM5714_TORCH_MIN_UA) / SM5714_TORCH_STEP_UA + 1;
	chg->torch.brightness_set_blocking = sm5714_torch_set;
	chg->torch.brightness_get = sm5714_torch_get;
	init.fwnode = node;
	init.devicename = "sm5714";
	init.default_label = "torch";
	return devm_led_classdev_register_ext(chg->dev, &chg->torch, &init);
}

static bool sm5714_chg_update_temp(struct sm5714_chg *chg)
{
	int battery, charger;
	int min_temp = SM5714_CHG_TEMP_MIN;
	int max_temp = SM5714_CHG_TEMP_MAX;

	if (iio_read_channel_processed(chg->battery_temp, &battery) ||
	    iio_read_channel_processed(chg->charger_temp, &charger)) {
		chg->temp_ok = false;
		return false;
	}

	/* ADC7 IIO temperature channels report millidegrees Celsius. */
	battery /= 100;
	charger /= 100;
	if (!chg->temp_ok) {
		min_temp += SM5714_CHG_TEMP_HYST;
		max_temp -= SM5714_CHG_TEMP_HYST;
	}

	chg->temp_ok = battery >= min_temp && battery <= max_temp &&
		       charger > SM5714_CHG_TEMP_MIN && charger <= SM5714_CHG_TEMP_CHARGER_MAX;
	return chg->temp_ok;
}

/* Preserve the boot firmware's charge settings when isolating its input. */
static int sm5714_chg_sync_port(struct sm5714_chg *chg, int health)
{
	bool suspend = health == POWER_SUPPLY_HEALTH_OVERVOLTAGE ||
		       health == POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
	u8 mode, next_mode;
	int ret;

	if (suspend && (chg->torch_step || chg->torch_restore)) {
		ret = sm5714_torch_off(chg);
		if (ret)
			return ret;
	}
	if (chg->direct_isolated ||
	    (!suspend && (health != POWER_SUPPLY_HEALTH_GOOD || !chg->buck_suspended)))
		return 0;

	ret = sm5714_chg_get_field(chg, SM5714_CHG_REG_CNTL2, SM5714_CHG_CNTL2_OP_MODE, &mode);
	if (ret)
		return ret;
	if (suspend && mode != SM5714_CHG_OP_MODE_CHG_ON_VBUS)
		return mode == SM5714_CHG_OP_MODE_SUSPEND ? 0 : -EBUSY;
	if (!suspend && mode != SM5714_CHG_OP_MODE_SUSPEND) {
		chg->buck_suspended = false;
		return 0;
	}
	if (!suspend && chg->managed) {
		ret = sm5714_chg_disable(chg);
		if (ret)
			return ret;
		chg->charging = false;
		chg->resync = false;
	}

	next_mode = suspend ? SM5714_CHG_OP_MODE_SUSPEND : SM5714_CHG_OP_MODE_CHG_ON_VBUS;
	ret = regmap_update_bits(chg->regmap, SM5714_CHG_REG_CNTL2,
				 SM5714_CHG_CNTL2_OP_MODE, next_mode);
	if (!ret) {
		chg->buck_suspended = suspend;
		if (!suspend)
			usleep_range(10000, 11000);
	}
	return ret;
}

/* Called with chg->lock held */
static void sm5714_chg_manage(struct sm5714_chg *chg, bool vbus,
			      bool watchdog_expired)
{
	bool want;
	int ret;

	if (!chg->managed || chg->torch_restore)
		return;

	want = chg->behaviour_auto && vbus && chg->float_uv &&
	       sm5714_chg_update_temp(chg);

	if (want && (!chg->charging || chg->resync || watchdog_expired)) {
		ret = sm5714_chg_enable(chg);
		if (!ret) {
			chg->resync = false;
			chg->charging = true;
			return;
		}
		dev_err_ratelimited(chg->dev, "failed to enable charging: %d\n", ret);
		if (ret == -EBUSY)
			return;
	} else if (want) {
		/* The kick bit is written even if it reads back set. */
		ret = regmap_write_bits(chg->regmap, SM5714_CHG_REG_WDTCNTL,
					SM5714_CHG_WDTCNTL_KICK,
					SM5714_CHG_WDTCNTL_KICK);
		if (!ret)
			return;
		dev_err_ratelimited(chg->dev, "failed to service watchdog: %d\n", ret);
	} else if (!chg->charging && !chg->resync) {
		return;
	}

	ret = sm5714_chg_disable(chg);
	chg->resync = ret != 0;
	chg->charging = false;
	if (ret)
		dev_err_ratelimited(chg->dev, "failed to disable charging: %d\n", ret);
}

static void sm5714_chg_poll(struct work_struct *work)
{
	struct sm5714_chg *chg = container_of(work, struct sm5714_chg,
					      poll_work.work);
	bool changed = false;
	unsigned int interval = SM5714_CHG_POLL_MS;
	enum power_supply_usb_type usb_type = POWER_SUPPLY_USB_TYPE_UNKNOWN;
	u8 st1, st2, st3;
	bool vbus;
	int health, ret;

	mutex_lock(&chg->lock);
	if (chg->stopping) {
		mutex_unlock(&chg->lock);
		return;
	}

	health = sm5714_chg_port_health(chg);
	changed = health != chg->port_health;
	chg->port_health = health;
	if (chg->otg && health != POWER_SUPPLY_HEALTH_GOOD)
		chg->otg_stopping = true;
	if (!sm5714_chg_read(chg, SM5714_CHG_REG_STATUS3, &st3)) {
		if (chg->otg && (st3 & SM5714_CHG_STATUS3_OTGFAIL))
			chg->otg_stopping = true;

		st3 &= SM5714_CHG_STATUS3_HEALTH;
		changed |= st3 != chg->last_health_flags;
		chg->last_health_flags = st3;
	}
	if (chg->otg_stopping && sm5714_otg_off(chg))
		dev_err_ratelimited(chg->dev, "failed to turn off OTG VBUS\n");
	ret = sm5714_chg_sync_port(chg, health);
	if (ret) {
		dev_err_ratelimited(chg->dev, "failed to apply USB-C input protection: %d\n", ret);
		interval = SM5714_OTG_SETTLE_MS;
	}
	if (chg->otg_restore)
		interval = SM5714_OTG_SETTLE_MS;
	if (chg->otg_settled && time_after_eq(jiffies, chg->otg_settled))
		chg->otg_settled = 0;
	if (chg->torch_step || chg->torch_restore)
		interval = SM5714_TORCH_POLL_MS;

	if (!sm5714_chg_read(chg, SM5714_CHG_REG_STATUS1, &st1) &&
	    !sm5714_chg_read(chg, SM5714_CHG_REG_STATUS2, &st2)) {
		vbus = sm5714_chg_has_input(chg, st1);
		usb_type = sm5714_muic_usb_type(chg, vbus);
		if (!vbus)
			st1 &= ~SM5714_CHG_STATUS1_VBUSPOK;
		changed |= st1 != chg->last_status1 || st2 != chg->last_status2;
		chg->last_status1 = st1;
		chg->last_status2 = st2;
		if (chg->torch_step && health == POWER_SUPPLY_HEALTH_GOOD) {
			ret = (st1 & SM5714_CHG_STATUS1_VBUSOVP) ? -ERANGE :
			      sm5714_torch_prepare(chg, vbus);
			if (ret)
				sm5714_torch_off(chg);
		} else if (!chg->torch_step && chg->torch_restore &&
			   health == POWER_SUPPLY_HEALTH_GOOD) {
			sm5714_torch_restore(chg);
		}

		sm5714_chg_manage(chg, vbus && health == POWER_SUPPLY_HEALTH_GOOD &&
				  !chg->buck_suspended, st2 & SM5714_CHG_STATUS2_WDTMROFF);
	} else {
		if (chg->torch_step || chg->torch_restore)
			sm5714_torch_off(chg);
		sm5714_chg_manage(chg, false, false);
	}

	changed |= usb_type != chg->last_usb_type;
	chg->last_usb_type = usb_type;
	mutex_unlock(&chg->lock);

	if (changed)
		power_supply_changed(chg->psy);

	schedule_delayed_work(&chg->poll_work,
			      msecs_to_jiffies(interval));
}

static const enum power_supply_property sm5714_chg_properties[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static int sm5714_chg_get_property(struct power_supply *psy,
				   enum power_supply_property psp,
				   union power_supply_propval *val)
{
	struct sm5714_chg *chg = power_supply_get_drvdata(psy);
	u8 v = 0;
	int ret;

	guard(mutex)(&chg->lock);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		ret = sm5714_chg_read(chg, SM5714_CHG_REG_STATUS1, &v);
		val->intval = sm5714_chg_has_input(chg, v);
		return ret;
	case POWER_SUPPLY_PROP_USB_TYPE:
		ret = sm5714_chg_read(chg, SM5714_CHG_REG_STATUS1, &v);
		if (ret)
			return ret;
		val->intval = sm5714_muic_usb_type(chg, sm5714_chg_has_input(chg, v));
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		return sm5714_chg_get_status(chg, &val->intval);
	case POWER_SUPPLY_PROP_HEALTH:
		if (chg->direct_isolated && !sm5714_chg_update_temp(chg)) {
			val->intval = POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
			return 0;
		}
		return sm5714_chg_get_health(chg, &val->intval);
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		return sm5714_chg_get_charge_type(chg, &val->intval);
	case POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR:
		if (chg->direct_isolated) {
			ret = sm5714_chg_get_field(chg, SM5714_CHG_REG_CNTL2,
						   SM5714_CHG_CNTL2_OP_MODE, &v);
			if (!ret)
				val->intval = v == SM5714_CHG_OP_MODE_SUSPEND ?
					POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE :
					POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE;
			return ret;
		}
		ret = sm5714_chg_read(chg, SM5714_CHG_REG_CNTL1, &v);
		if (chg->managed)
			val->intval = chg->behaviour_auto ?
				POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO :
				POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE;
		else
			val->intval = (v & SM5714_CHG_CNTL1_ENQ4FET) ?
				POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO :
				POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE;
		return ret;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		ret = sm5714_chg_get_field(chg, SM5714_CHG_REG_VBUSCNTL,
					   SM5714_CHG_VBUSCNTL_LIMIT, &v);
		val->intval = (100 + v * 25) * 1000;
		return ret;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		ret = sm5714_chg_read(chg, SM5714_CHG_REG_CHGCNTL2, &v);
		val->intval = sm5714_chg_fcc_decode(v);
		return ret;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		ret = sm5714_chg_get_field(chg, SM5714_CHG_REG_CHGCNTL4,
					   SM5714_CHG_CHGCNTL4_BATREG, &v);
		val->intval = sm5714_chg_batreg_decode(v) * 1000;
		return ret;
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
		ret = sm5714_chg_get_field(chg, SM5714_CHG_REG_CHGCNTL5,
					   SM5714_CHG_CHGCNTL5_TOPOFF, &v);
		val->intval = sm5714_chg_topoff_decode(v) * 1000;
		return ret;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = "SM5714";
		return 0;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "Silicon Mitus";
		return 0;
	default:
		return -EINVAL;
	}
}

static int sm5714_chg_direct_isolate(struct sm5714_chg *chg)
{
	unsigned int factory;
	int ret;

	if (!chg->muic || chg->port_health != POWER_SUPPLY_HEALTH_GOOD ||
	    chg->otg_restore || chg->torch_step || chg->torch_restore)
		return -EBUSY;
	if (!sm5714_chg_update_temp(chg))
		return -ERANGE;
	ret = regmap_read(chg->regmap, SM5714_CHG_REG_FACTORY1, &factory);
	if (ret)
		return ret;
	if (factory & SM5714_CHG_FACTORY1_BYPASS)
		return -EBUSY;

	ret = sm5714_chg_disable(chg);
	if (ret)
		return ret;
	chg->charging = false;
	chg->resync = false;
	ret = regmap_update_bits(chg->regmap, SM5714_CHG_REG_CNTL2, SM5714_CHG_CNTL2_OP_MODE,
				  SM5714_CHG_OP_MODE_SUSPEND);
	if (!ret) {
		chg->direct_isolated = true;
		chg->behaviour_auto = false;
	}
	return ret;
}

static int sm5714_chg_direct_restore(struct sm5714_chg *chg)
{
	unsigned int vbus;
	int ret;

	ret = regmap_read(chg->muic, SM5714_MUIC_VBUS_STATUS, &vbus);
	if (ret < 0)
		return ret;
	if (vbus & SM5714_MUIC_VBUS_PRESENT) {
		ret = sm5714_muic_vbus_mv(chg);
		if (ret < 0)
			return ret;
		if (ret > SM5714_TORCH_MAX_VBUS_MV)
			return -EBUSY;
	}

	/* Restore input power only after the normal connector checks run. */
	chg->direct_isolated = false;
	chg->buck_suspended = true;
	return 0;
}

static int sm5714_chg_set_property(struct power_supply *psy,
				   enum power_supply_property psp,
				   const union power_supply_propval *val)
{
	struct sm5714_chg *chg = power_supply_get_drvdata(psy);
	int ret = 0;

	if (psp == POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT) {
		int ma;

		if (val->intval < 0)
			return -EINVAL;

		/* Keep the board's USB limit when the source advertises more. */
		ma = min(val->intval / 1000, SM5714_CHG_USB_INPUT_MA);
		ma = 100 + sm5714_chg_vbus_limit_encode(ma) * 25;
		{
			guard(mutex)(&chg->lock);

			if (chg->stopping)
				return -ESHUTDOWN;
			ret = sm5714_chg_set_input_limit(chg, ma);
			if (!ret)
				chg->input_limit_ma = ma;
		}
		if (!ret)
			power_supply_changed(psy);
		return ret;
	}

	if (psp != POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR)
		return -EINVAL;

	switch (val->intval) {
	case POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO:
		if (!chg->float_uv)
			return -EOPNOTSUPP;
		break;
	case POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE:
		break;
	case POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE:
		if (!IS_ENABLED(CONFIG_SAMSUNG_DIRECT_CHARGING))
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	mutex_lock(&chg->lock);
	if (!chg->ready || chg->stopping) {
		mutex_unlock(&chg->lock);
		return -ESHUTDOWN;
	}
	if (val->intval == POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE) {
		ret = sm5714_chg_direct_isolate(chg);
		goto update;
	}
	if (chg->direct_isolated) {
		if (val->intval != POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO) {
			ret = -EBUSY;
			goto update;
		}
		ret = sm5714_chg_direct_restore(chg);
		if (ret)
			goto update;
	}
	if (!chg->managed) {
		/* Start from a known state when taking over */
		chg->managed = true;
		chg->resync = true;
	}
	chg->behaviour_auto = val->intval == POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO;
	if (!chg->behaviour_auto) {
		/* Complete the handoff before another charger can take the load. */
		ret = sm5714_chg_disable(chg);
		chg->resync = ret != 0;
		if (!ret)
			chg->charging = false;
	}

update:
	mod_delayed_work(system_wq, &chg->poll_work, 0);
	mutex_unlock(&chg->lock);

	if (!ret)
		power_supply_changed(psy);
	return ret;
}

static int sm5714_chg_property_is_writeable(struct power_supply *psy,
					    enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR;
}

static void sm5714_chg_external_power_changed(struct power_supply *psy)
{
	struct sm5714_chg *chg = power_supply_get_drvdata(psy);

	guard(mutex)(&chg->lock);
	if (chg->ready && !chg->stopping)
		mod_delayed_work(system_wq, &chg->poll_work, 0);
}

static const struct power_supply_desc sm5714_chg_desc = {
	.name = "sm5714-charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) | BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) | BIT(POWER_SUPPLY_USB_TYPE_DCP),
	.properties = sm5714_chg_properties,
	.num_properties = ARRAY_SIZE(sm5714_chg_properties),
	.get_property = sm5714_chg_get_property,
	.set_property = sm5714_chg_set_property,
	.property_is_writeable = sm5714_chg_property_is_writeable,
	.external_power_changed = sm5714_chg_external_power_changed,
	.charge_behaviours = BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO) |
			     BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE) |
			     (IS_ENABLED(CONFIG_SAMSUNG_DIRECT_CHARGING) ?
			      BIT(POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE) : 0),
};

static void sm5714_chg_get_limits(struct sm5714_chg *chg)
{
	struct power_supply_battery_info *info;
	int ret;

	ret = power_supply_get_battery_info(chg->psy, &info);
	if (ret) {
		dev_info(chg->dev, "no monitored-battery, charging control disabled\n");
		return;
	}

	if (info->constant_charge_voltage_max_uv <= 0 ||
	    info->constant_charge_current_max_ua <= 0 ||
	    info->charge_term_current_ua <= 0) {
		dev_warn(chg->dev, "incomplete battery info, charging control disabled\n");
		goto put;
	}

	chg->float_uv = min(info->constant_charge_voltage_max_uv,
			    SM5714_CHG_FLOAT_MAX_UV);
	chg->charge_ua = min(info->constant_charge_current_max_ua,
			     SM5714_CHG_USB_CHARGE_UA);
	chg->term_ua = min(info->charge_term_current_ua, chg->charge_ua);
put:
	power_supply_put_battery_info(chg->psy, info);
}

static void sm5714_chg_dump(struct sm5714_chg *chg)
{
	u8 cntl1 = 0, cntl2 = 0, vbus = 0, fcc = 0, batreg = 0, wdt = 0;
	u8 st1 = 0, st2 = 0, st3 = 0;

	sm5714_chg_read(chg, SM5714_CHG_REG_STATUS1, &st1);
	sm5714_chg_read(chg, SM5714_CHG_REG_STATUS2, &st2);
	sm5714_chg_read(chg, SM5714_CHG_REG_STATUS3, &st3);
	sm5714_chg_read(chg, SM5714_CHG_REG_CNTL1, &cntl1);
	sm5714_chg_read(chg, SM5714_CHG_REG_CNTL2, &cntl2);
	sm5714_chg_read(chg, SM5714_CHG_REG_VBUSCNTL, &vbus);
	sm5714_chg_read(chg, SM5714_CHG_REG_CHGCNTL2, &fcc);
	sm5714_chg_read(chg, SM5714_CHG_REG_CHGCNTL4, &batreg);
	sm5714_chg_read(chg, SM5714_CHG_REG_WDTCNTL, &wdt);

	dev_info(chg->dev,
		 "status %02x %02x %02x, cntl1 %02x (ENQ4FET %d), mode %u, input %d mA, fcc %d mA, float %d mV, wdt %02x\n",
		 st1, st2, st3, cntl1, !!(cntl1 & SM5714_CHG_CNTL1_ENQ4FET),
		 (unsigned int)FIELD_GET(SM5714_CHG_CNTL2_OP_MODE, cntl2),
		 100 + (int)FIELD_GET(SM5714_CHG_VBUSCNTL_LIMIT, vbus) * 25,
		 sm5714_chg_fcc_decode(fcc) / 1000,
		 sm5714_chg_batreg_decode(FIELD_GET(SM5714_CHG_CHGCNTL4_BATREG, batreg)),
		 wdt);
}

static void sm5714_chg_cancel_work(void *data)
{
	struct sm5714_chg *chg = data;

	scoped_guard(mutex, &chg->lock) {
		chg->stopping = true;
		sm5714_torch_off(chg);
		sm5714_otg_off(chg);
	}
	cancel_delayed_work_sync(&chg->poll_work);
}

static int sm5714_chg_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config psy_cfg = {};
	struct sm5714_chg *chg;
	u8 id;
	int ret;

	chg = devm_kzalloc(dev, sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;

	chg->dev = dev;
	chg->input_limit_ma = SM5714_CHG_USB_INPUT_MA;
	chg->port_monitored = device_property_present(dev, "power-supplies") ||
			      device_property_present(dev, "supplied-from");
	chg->port_health = chg->port_monitored ? POWER_SUPPLY_HEALTH_UNKNOWN :
			   POWER_SUPPLY_HEALTH_GOOD;
	chg->battery_temp = devm_iio_channel_get(dev, "battery-temp");
	if (IS_ERR(chg->battery_temp))
		return dev_err_probe(dev, PTR_ERR(chg->battery_temp),
				     "battery thermistor unavailable\n");

	chg->charger_temp = devm_iio_channel_get(dev, "charger-temp");
	if (IS_ERR(chg->charger_temp))
		return dev_err_probe(dev, PTR_ERR(chg->charger_temp),
				     "charger thermistor unavailable\n");

	i2c_set_clientdata(client, chg);

	ret = devm_mutex_init(dev, &chg->lock);
	if (ret)
		return ret;

	INIT_DELAYED_WORK(&chg->poll_work, sm5714_chg_poll);

	chg->regmap = devm_regmap_init_i2c(client, &sm5714_chg_regmap_config);
	if (IS_ERR(chg->regmap))
		return dev_err_probe(dev, PTR_ERR(chg->regmap),
				     "failed to init regmap\n");

	ret = sm5714_chg_read(chg, SM5714_CHG_REG_DEVICEID, &id);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read device id\n");

	/* Same check as the downstream mfd core */
	if (FIELD_GET(SM5714_CHG_DEVICEID_VENDOR, id) != 0x1)
		return dev_err_probe(dev, -ENODEV,
				     "unexpected device id 0x%02x\n", id);

	dev_info(dev, "SM5714 rev %lu\n", FIELD_GET(GENMASK(7, 3), id));
	sm5714_chg_dump(chg);
	ret = sm5714_muic_init(chg, client);
	if (ret)
		dev_warn(dev, "MUIC unavailable: %d\n", ret);

	psy_cfg.drv_data = chg;
	psy_cfg.fwnode = dev_fwnode(dev);

	chg->psy = devm_power_supply_register(dev, &sm5714_chg_desc, &psy_cfg);
	if (IS_ERR(chg->psy))
		return dev_err_probe(dev, PTR_ERR(chg->psy),
				     "failed to register power supply\n");

	sm5714_chg_get_limits(chg);

	if (enable_charging && chg->float_uv) {
		chg->managed = true;
		chg->behaviour_auto = true;
		/* Start from a known state */
		chg->resync = true;
	}

	ret = sm5714_otg_register(chg, client);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register OTG VBUS\n");
	ret = sm5714_torch_register(chg);
	if (ret == -EPROBE_DEFER)
		return ret;
	if (ret)
		dev_warn(dev, "failed to register torch: %d\n", ret);

	ret = devm_add_action_or_reset(dev, sm5714_chg_cancel_work, chg);
	if (ret)
		return ret;

	guard(mutex)(&chg->lock);
	chg->ready = true;
	schedule_delayed_work(&chg->poll_work, 0);

	return 0;
}

static void sm5714_chg_shutdown(struct i2c_client *client)
{
	struct sm5714_chg *chg = i2c_get_clientdata(client);
	int health;

	sm5714_chg_cancel_work(chg);

	mutex_lock(&chg->lock);
	health = sm5714_chg_port_health(chg);
	sm5714_chg_sync_port(chg, health);
	if (chg->managed) {
		/* Downstream sm5714_charger_shutdown() */
		regmap_clear_bits(chg->regmap, SM5714_CHG_REG_CNTL1,
				  SM5714_CHG_CNTL1_ENQ4FET);
		if (health == POWER_SUPPLY_HEALTH_GOOD && !chg->buck_suspended &&
		    !chg->direct_isolated)
			regmap_update_bits(chg->regmap, SM5714_CHG_REG_CNTL2,
					   SM5714_CHG_CNTL2_OP_MODE,
					   SM5714_CHG_OP_MODE_CHG_ON_VBUS);
		sm5714_chg_set_input_limit(chg, SM5714_CHG_DEFAULT_INPUT_MA);
	}
	mutex_unlock(&chg->lock);
}

static int sm5714_chg_resume(struct device *dev)
{
	struct sm5714_chg *chg = dev_get_drvdata(dev);

	mod_delayed_work(system_wq, &chg->poll_work, 0);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(sm5714_chg_pm_ops, NULL, sm5714_chg_resume);

static const struct of_device_id sm5714_chg_of_match[] = {
	{ .compatible = "siliconmitus,sm5714-charger" },
	{ }
};
MODULE_DEVICE_TABLE(of, sm5714_chg_of_match);

static const struct i2c_device_id sm5714_chg_id[] = {
	{ "sm5714-charger" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sm5714_chg_id);

static struct i2c_driver sm5714_chg_driver = {
	.driver = {
		.name = "sm5714-charger",
		.of_match_table = sm5714_chg_of_match,
		.pm = pm_sleep_ptr(&sm5714_chg_pm_ops),
	},
	.probe = sm5714_chg_probe,
	.shutdown = sm5714_chg_shutdown,
	.id_table = sm5714_chg_id,
};
module_i2c_driver(sm5714_chg_driver);

MODULE_AUTHOR("Phapoom Saksri <hello@mindhas403.dev>");
MODULE_DESCRIPTION("Silicon Mitus SM5714 charger driver");
MODULE_LICENSE("GPL");
