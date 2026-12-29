/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_SAMSUNG_SEC_BOOTSTAT_H
#define _LINUX_SAMSUNG_SEC_BOOTSTAT_H

#include <linux/types.h>

enum sec_bootstat_suspend_event {
	SEC_BOOTSTAT_SYNC_START,
	SEC_BOOTSTAT_SYNC_END,
	SEC_BOOTSTAT_FREEZE_START,
	SEC_BOOTSTAT_FREEZE_END,
	SEC_BOOTSTAT_CONSOLE,
	SEC_BOOTSTAT_SUSPEND_EVENTS,
};

#ifdef CONFIG_SEC_BOOTSTAT
void sec_bootstat_initcall(unsigned int level);
void sec_bootstat_pmsg(const char __user *buf, size_t count);
void sec_bootstat_suspend(enum sec_bootstat_suspend_event event);
#else
static inline void sec_bootstat_initcall(unsigned int level) {}
static inline void sec_bootstat_pmsg(const char __user *buf, size_t count) {}
static inline void sec_bootstat_suspend(enum sec_bootstat_suspend_event event) {}
#endif

#endif
