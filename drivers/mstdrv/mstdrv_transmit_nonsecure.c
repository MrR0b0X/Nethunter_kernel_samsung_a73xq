// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2015-2019 Samsung Electronics Co., Ltd. */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>

#include "mstdrv.h"

#define MST_BIT_US 300
#define MST_PADDING_BITS 28

/* Fixed factory diagnostic tracks supplied by the Samsung A52s source. */
static const u8 track1[] = { 69, 98, 21, 84, 82, 84, 81, 88, 16, 22, 22,
		81, 87, 16, 21, 88, 88, 22, 62, 104, 117, 97,
		110, 103, 79, 37, 110, 121, 97, 110, 103, 64,
		64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 62,
		81, 82, 81, 16, 81, 16, 81, 16, 16, 16, 16, 16,
		16, 82, 21, 25, 16, 81, 16, 16, 16, 16, 16, 16,
		19, 88, 19, 16, 16, 16, 16, 16, 16, 31, 70
};

static const u8 track2[] = { 11, 22, 16, 1, 16, 21, 22, 7, 8, 19, 22, 19,
		25, 2, 25, 8, 8, 13, 2, 21, 16, 1, 16, 16, 16,
		21, 16, 16, 16, 16, 22, 16, 16, 7, 19, 25, 19, 16, 31, 13
};

static bool mst_write_bit(struct gpio_desc *data, bool level, bool bit)
{
	gpiod_set_value(data, level);
	if (!bit) {
		udelay(MST_BIT_US);
		return !level;
	}

	udelay(MST_BIT_US / 2);
	gpiod_set_value(data, !level);
	udelay(MST_BIT_US / 2);
	return level;
}

void samsung_mst_transmit_gpio(struct gpio_desc *enable, struct gpio_desc *data,
			       unsigned int track)
{
	const u8 *symbols = track == 1 ? track1 : track2;
	unsigned int nr_symbols = track == 1 ? ARRAY_SIZE(track1) : ARRAY_SIZE(track2);
	unsigned int bits_per_symbol = track == 1 ? 7 : 5;
	unsigned long flags;
	bool level = false;
	unsigned int i, bit;

	gpiod_set_value(data, 0);
	gpiod_set_value_cansleep(enable, 0);
	udelay(300);
	gpiod_set_value_cansleep(enable, 1);
	msleep(11);

	/* The stock transmitter requires uninterrupted GPIO bit timing. */
	local_irq_save(flags);
	for (i = 0; i < MST_PADDING_BITS; i++)
		level = mst_write_bit(data, level, false);

	for (i = 0; i < nr_symbols; i++)
		for (bit = 0; bit < bits_per_symbol; bit++)
			level = mst_write_bit(data, level, symbols[i] & BIT(bit));

	for (i = 0; i < MST_PADDING_BITS; i++)
		level = mst_write_bit(data, level, false);
	local_irq_restore(flags);

	gpiod_set_value_cansleep(enable, 0);
	gpiod_set_value(data, 0);
}
