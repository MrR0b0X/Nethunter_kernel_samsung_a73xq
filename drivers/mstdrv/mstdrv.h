/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SAMSUNG_MSTDRV_H
#define _SAMSUNG_MSTDRV_H

struct gpio_desc;

void samsung_mst_transmit_gpio(struct gpio_desc *enable, struct gpio_desc *data,
			       unsigned int track);

#endif
