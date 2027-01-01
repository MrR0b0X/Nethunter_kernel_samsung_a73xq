/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_SAMSUNG_INPUT_BOOSTER_H
#define _LINUX_SAMSUNG_INPUT_BOOSTER_H

#include <linux/input.h>
#include <linux/workqueue.h>

/* Samsung input_booster,type values in the SM7325 overlays. */
enum ib_type {
	IB_KEY, IB_TOUCH_KEY, IB_TOUCH, IB_MULTI_TOUCH, IB_KEYBOARD,
	IB_MOUSE, IB_WHEEL, IB_HOVER, IB_PEN, IB_COUNT,
};

struct ib_profile {
	unsigned int head_ms, tail_ms;
	u32 cpu[2], ddr[2];
	unsigned long head_end, tail_end;
	unsigned int contacts;
	bool active;
};

struct input_booster {
	struct input_handler handler;
	struct delayed_work work;
	spinlock_t lock;
	struct ib_profile profiles[IB_COUNT];
	struct ib_qos *qos;
};

int ib_register_handler(struct input_booster *ib);
int ib_init_qos(struct device *dev, struct input_booster *ib);
void ib_set_qos(struct input_booster *ib, u32 cpu, u32 ddr);
void ib_contact(struct input_booster *ib, enum ib_type type, bool down);
void ib_trigger(struct input_booster *ib, enum ib_type type);

#endif
