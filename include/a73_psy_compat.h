/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Linux 6.12 power_supply_get_property()/power_supply_set_property() reject any
 * property not listed in psy->desc->properties[] (including Samsung's extended
 * POWER_SUPPLY_EXT_PROP_* values and unlisted standard properties such as
 * CHARGE_CONTROL_LIMIT / CONSTANT_CHARGE_VOLTAGE). Samsung's own psy_do_property()
 * invokes psy->desc->{get,set}_property() directly; mirror that for A73 S2MU106
 * sub-drivers so fuelgauge/charger/pmeter/usbpd cross-calls succeed on 6.12.
 */
#ifndef A73_PSY_COMPAT_H
#define A73_PSY_COMPAT_H

#include <linux/power_supply.h>

static inline int a73_psy_get_property(struct power_supply *psy,
				       enum power_supply_property psp,
				       union power_supply_propval *val)
{
	if (!psy || !psy->desc || !psy->desc->get_property)
		return -EINVAL;
	return psy->desc->get_property(psy, psp, val);
}

static inline int a73_psy_set_property(struct power_supply *psy,
				       enum power_supply_property psp,
				       const union power_supply_propval *val)
{
	if (!psy || !psy->desc || !psy->desc->set_property)
		return -EINVAL;
	return psy->desc->set_property(psy, psp, val);
}

#define power_supply_get_property(psy, psp, val) a73_psy_get_property((psy), (psp), (val))
#define power_supply_set_property(psy, psp, val) a73_psy_set_property((psy), (psp), (val))

#endif /* A73_PSY_COMPAT_H */
