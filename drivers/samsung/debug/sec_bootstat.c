// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung boot and suspend statistics.
 * Copyright (C) 2014-2019 Samsung Electronics Co., Ltd.
 * Based on the Samsung OSRC bootstat driver and Qualcomm boot statistics.
 */

#include <linux/bitmap.h>
#include <linux/device.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/proc_fs.h>
#include <linux/samsung/sec_bootstat.h>
#include <linux/sec_class.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#define MAX_BOOT_MESSAGES	100
#define BOOT_MESSAGE_LEN	90
#define ENHANCED_BOOT_WINDOW_MS	10000
#define BOOT_COMPLETE		"!@Boot: bootcomplete"

struct boot_time {
	u64 mpm_ms;
	u64 kernel_ms;
};

struct boot_log {
	struct boot_time time;
	char message[BOOT_MESSAGE_LEN];
};

static DEFINE_MUTEX(bootstat_lock);
static void __iomem *sleep_counter;
static u32 counter_hz;

static const char * const bootloader_names[] = {
	"Uefi start",
	"Linux loader start",
	"Linux start",
};

static struct boot_time bootloader_times[ARRAY_SIZE(bootloader_names)];
static bool bootloader_available;

static const char * const initcall_names[] = {
	"early", "core", "postcore", "arch", "subsys", "fs", "device", "late",
};

static struct boot_time initcall_times[ARRAY_SIZE(initcall_names)];

static const char * const boot_events[] = {
	"!@Boot: start init process",
	"!@Boot: Begin of preload()",
	"!@Boot: End of preload()",
	"!@Boot: Entered the Android system server!",
	"!@Boot: Start PackageManagerService",
	"!@Boot: End PackageManagerService",
	"!@Boot_DEBUG: start networkManagement",
	"!@Boot_DEBUG: end networkManagement",
	"!@Boot: Loop forever",
	"!@Boot: performEnableScreen",
	"!@Boot: Enabling Screen!",
	"!@Boot: bootcomplete",
	"!@Boot_DEBUG: finishUserUnlockedCompleted",
	"!@Boot: setIconVisibility: ims_volte: [SHOW]",
	"!@Boot_DEBUG: Launcher.onCreate()",
	"!@Boot_DEBUG: Launcher.onResume()",
	"!@Boot_DEBUG: Launcher.LoaderTask.run() start",
	"!@Boot_DEBUG: Launcher - FinishFirstBind",
	"!@Boot: Voice SVC is acquired",
	"!@Boot: Data SVC is acquired",
	"!@Boot_SVC : PhoneApp OnCrate",
	"!@Boot_SVC : RIL_UNSOL_RIL_CONNECTED",
	"!@Boot_SVC : setRadioPower on",
	"!@Boot_SVC : setUiccSubscription",
	"!@Boot_SVC : SIM onAllRecordsLoaded",
	"!@Boot_SVC : RUIM onAllRecordsLoaded",
	"!@Boot_SVC : SetupDataRecordsLoaded",
	"!@Boot_SVC : setupDataCall",
	"!@Boot_SVC : Response setupDataCall",
	"!@Boot_SVC : onDataConnectionAttached",
	"!@Boot_SVC : IMSI Ready",
	"!@Boot_SVC : completeConnection",
	"!@Boot_SVC : CS Registered",
	"!@Boot_SVC : GPRS Attached",
	"!@Boot: Factory Process [Boot Completed]",
};

static struct boot_time event_times[ARRAY_SIZE(boot_events)];
static DECLARE_BITMAP(event_seen, ARRAY_SIZE(boot_events));
static unsigned int event_order[ARRAY_SIZE(boot_events)];
static unsigned int event_count;
static u64 boot_complete_ms;

static struct boot_log enhanced_events[MAX_BOOT_MESSAGES];
static unsigned int enhanced_count;
static struct boot_log systemserver_events[MAX_BOOT_MESSAGES];
static unsigned int systemserver_count;

static const char * const suspend_names[] = {
	[SEC_BOOTSTAT_SYNC_START] = "Syncing FS+",
	[SEC_BOOTSTAT_SYNC_END] = "Syncing FS-",
	[SEC_BOOTSTAT_FREEZE_START] = "Freeze User Process+",
	[SEC_BOOTSTAT_FREEZE_END] = "Freeze User Process-",
	[SEC_BOOTSTAT_CONSOLE] = "Suspending console",
};

static struct boot_time suspend_times[SEC_BOOTSTAT_SUSPEND_EVENTS];
static unsigned int suspend_sequence[SEC_BOOTSTAT_SUSPEND_EVENTS];
static unsigned int suspend_count;

static u64 bootstat_ticks_ms(u32 ticks)
{
	return DIV_ROUND_DOWN_ULL((u64)ticks * MSEC_PER_SEC, counter_hz);
}

static struct boot_time bootstat_now(void)
{
	struct boot_time time = {
		.kernel_ms = div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC),
	};

	if (sleep_counter)
		time.mpm_ms = bootstat_ticks_ms(readl_relaxed(sleep_counter));
	else
		time.mpm_ms = time.kernel_ms;
	return time;
}

void __init sec_bootstat_initcall(unsigned int level)
{
	if (level < ARRAY_SIZE(initcall_times))
		initcall_times[level] = bootstat_now();
}

void sec_bootstat_suspend(enum sec_bootstat_suspend_event event)
{
	guard(mutex)(&bootstat_lock);
	if (event == SEC_BOOTSTAT_CONSOLE)
		suspend_count = (suspend_count + 1) % 1000;
	suspend_times[event] = bootstat_now();
	suspend_sequence[event] = suspend_count;
}

static void bootstat_append(struct boot_log *log, unsigned int *len,
			    const char *message, struct boot_time time)
{
	if (*len >= MAX_BOOT_MESSAGES)
		return;
	strscpy(log[*len].message, message, sizeof(log[*len].message));
	log[*len].time = time;
	++*len;
}

static void bootstat_record(const char *message)
{
	static const char ebs_text[] = "!@Boot_EBS: ";
	static const char ebs_marker[] = "!@Boot_EBS_";
	static const char systemserver[] = "!@Boot_SystemServer: ";
	struct boot_time time;
	unsigned int i;

	if (!strstarts(message, "!@Boot"))
		return;

	guard(mutex)(&bootstat_lock);
	time = bootstat_now();

	if (strstarts(message, ebs_text) || strstarts(message, ebs_marker)) {
		if (!boot_complete_ms ||
		    time.kernel_ms - boot_complete_ms < ENHANCED_BOOT_WINDOW_MS) {
			if (strstarts(message, ebs_text))
				message += sizeof(ebs_text) - 1;
			bootstat_append(enhanced_events, &enhanced_count, message, time);
		}
		return;
	}
	if (strstarts(message, systemserver)) {
		if (!boot_complete_ms)
			bootstat_append(systemserver_events, &systemserver_count,
					message + sizeof(systemserver) - 1, time);
		return;
	}

	for (i = 0; i < ARRAY_SIZE(boot_events); i++) {
		if (strcmp(message, boot_events[i]))
			continue;
		if (!__test_and_set_bit(i, event_seen)) {
			event_times[i] = time;
			event_order[event_count++] = i;
			if (!strcmp(message, BOOT_COMPLETE))
				boot_complete_ms = time.kernel_ms;
		}
		break;
	}
}

void sec_bootstat_pmsg(const char __user *buf, size_t count)
{
	char message[BOOT_MESSAGE_LEN + 1];
	size_t len = min(count, sizeof(message) - 1);

	/* Android pmsg writes each writev segment through the file's write operation. */
	if (len < sizeof("!@Boot: ") - 1 || copy_from_user(message, buf, len))
		return;
	message[len] = '\0';
	bootstat_record(strim(message));
}
EXPORT_SYMBOL_GPL(sec_bootstat_pmsg);

static ssize_t boot_stat_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	char message[BOOT_MESSAGE_LEN + 1];

	strscpy(message, buf, sizeof(message));
	bootstat_record(strim(message));
	return count;
}
static DEVICE_ATTR(boot_stat, 0220, NULL, boot_stat_store);

static int boot_stat_show(struct seq_file *seq, void *unused)
{
	u64 prev = 0;
	unsigned int i;

	guard(mutex)(&bootstat_lock);
	seq_printf(seq, "%-48s%s%13s%13s\n", "boot event", "time(msec)", "ktime(msec)",
		   "delta(msec)");
	if (bootloader_available) {
		for (i = 0; i < ARRAY_SIZE(bootloader_names); i++) {
			u64 mpm = bootloader_times[i].mpm_ms;

			seq_printf(seq, "%-45s : %9llu    %9u    %9lld\n",
				   bootloader_names[i], mpm, 0, (s64)mpm - (s64)prev);
			prev = mpm;
		}
	}

	for (i = 0; i < event_count; i++) {
		unsigned int event = event_order[i];
		const struct boot_time *time = &event_times[event];

		seq_printf(seq, "%-45s : %9llu    %9llu    %9lld\n", boot_events[event],
			   time->mpm_ms, time->kernel_ms,
			   prev ? (s64)time->mpm_ms - (s64)prev : 0);
		prev = time->mpm_ms;
	}

	seq_puts(seq, "\nkernel extra info\n\n");
	prev = 0;
	for (i = 0; i < ARRAY_SIZE(initcall_names); i++) {
		u64 ms = initcall_times[i].kernel_ms;

		seq_printf(seq, "%-45s : %9u    %9llu    %9llu\n", initcall_names[i],
			   0, ms, ms >= prev ? ms - prev : 0);
		prev = ms;
	}
	seq_puts(seq, "\nSystemServer services that took long time\n\n");
	for (i = systemserver_count; i > 0; i--)
		seq_printf(seq, "%s\n", systemserver_events[i - 1].message);
	return 0;
}

static int enhanced_boot_stat_show(struct seq_file *seq, void *unused)
{
	u64 prev = 0;
	unsigned int i;

	guard(mutex)(&bootstat_lock);
	seq_printf(seq, "%-90s %6s %6s %6s\n", "boot event", "time", "ktime", "delta");
	seq_puts(seq, "BOOTLOADER - KERNEL\n");
	for (i = 0; i < ARRAY_SIZE(initcall_names); i++) {
		u64 ms = initcall_times[i].kernel_ms;

		seq_printf(seq, "%-90s %6u %6llu %6llu\n", initcall_names[i], 0,
			   ms, ms >= prev ? ms - prev : 0);
		prev = ms;
	}
	seq_puts(seq, "FRAMEWORK\n");
	for (i = 0; i < enhanced_count; i++) {
		const struct boot_log *log = &enhanced_events[i];

		seq_printf(seq, "%-90s %6llu %6llu", log->message,
			   log->time.mpm_ms, log->time.kernel_ms);
		if (log->message[0] == '!') {
			seq_printf(seq, " %6lld", (s64)log->time.kernel_ms - (s64)prev);
			prev = log->time.kernel_ms;
		}
		seq_putc(seq, '\n');
	}
	return 0;
}

static int suspend_resume_show(struct seq_file *seq, void *unused)
{
	unsigned int i;

	guard(mutex)(&bootstat_lock);
	seq_printf(seq, "%-53s : %6s    %s\n", "Suspend Resume Progress(Count)",
		   "time", "ktime");
	for (i = 0; i < ARRAY_SIZE(suspend_names); i++)
		seq_printf(seq, "%-45s(%6u) : %6llu    %6llu\n", suspend_names[i],
			   suspend_sequence[i], suspend_times[i].mpm_ms,
			   suspend_times[i].kernel_ms);
	return 0;
}

static void __init bootstat_read_imem(void)
{
	struct device_node *node;
	void __iomem *imem;
	u32 freq;

	node = of_find_compatible_node(NULL, NULL, "qcom,mpm2-sleep-counter");
	if (!node)
		return;

	if (!of_property_read_u32(node, "clock-frequency", &freq) && freq) {
		counter_hz = freq;
		sleep_counter = of_iomap(node, 0);
	}
	of_node_put(node);
	if (!sleep_counter)
		return;

	node = of_find_compatible_node(NULL, NULL, "qcom,msm-imem-boot_stats");
	if (!node)
		return;

	imem = of_iomap(node, 0);
	of_node_put(node);
	if (!imem)
		return;

	bootloader_times[0].mpm_ms = bootstat_ticks_ms(readl_relaxed(imem + 8));
	bootloader_times[1].mpm_ms = bootstat_ticks_ms(readl_relaxed(imem));
	bootloader_times[2].mpm_ms = bootstat_ticks_ms(readl_relaxed(imem + 4));
	bootloader_available = true;
	iounmap(imem);
}

static int __init sec_bootstat_init(void)
{
	struct proc_dir_entry *boot, *enhanced, *suspend;
	struct device *bsp;
	int ret;

	bootstat_read_imem();
	boot = proc_create_single("boot_stat", 0444, NULL, boot_stat_show);
	enhanced = proc_create_single("enhanced_boot_stat", 0444, NULL, enhanced_boot_stat_show);
	suspend = proc_create_single("suspend_resume", 0444, NULL, suspend_resume_show);
	if (!boot || !enhanced || !suspend) {
		ret = -ENOMEM;
		goto remove_proc;
	}

	bsp = sec_device_create(NULL, "bsp");
	if (IS_ERR(bsp)) {
		ret = PTR_ERR(bsp);
		goto remove_proc;
	}

	ret = device_create_file(bsp, &dev_attr_boot_stat);
	if (!ret)
		return 0;

	sec_device_destroy(bsp->devt);
remove_proc:
	proc_remove(suspend);
	proc_remove(enhanced);
	proc_remove(boot);
	return ret;
}
device_initcall(sec_bootstat_init);
