/*
 * drivers/usb/gadget/f_mtp_samsung.c
 *
 * Function Driver for USB MTP,
 * f_mtp_samsung.c -- MTP Driver, for MTP development,
 *
 * Copyright (C) 2009 by Samsung Electronics,
 * Author:Deepak M.G. <deepak.guru@samsung.com>,
 * Author:Madhukar.J  <madhukar.j@samsung.com>,
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

/*
 * f_mtp_samsung.c file is the driver for MTP device. Totally three
 * EndPoints will be configured in which 2 Bulk End Points
 * and 1 Interrupt End point. This driver will also register as
 * misc driver and exposes file operation functions to user space.
 */

/* Includes */
#include <linux/module.h>
#include <linux/compat.h>
#include <linux/pid.h>
#include <linux/rwsem.h>
#include <linux/init.h>
#include <linux/poll.h>
#include <linux/delay.h>
#include <linux/wait.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/types.h>
#include <linux/device.h>
#include <linux/miscdevice.h>
#include <linux/kernel.h>
#include <linux/kref.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/usb.h>
#include <linux/usb_usual.h>
#include <linux/usb/ch9.h>
#include <linux/usb/composite.h>
#include <linux/usb/gadget.h>
#include <linux/hardirq.h>
#include <linux/sched.h>
#include <asm-generic/siginfo.h>
#include <linux/kernel.h>
#include <linux/file.h>
#include <linux/configfs.h>
#include <linux/sched/signal.h>
#include "f_mtp.h"
#include "../configfs.h"

/*-------------------------------------------------------------------------*/
/*Only for Debug*/
#define DEBUG_MTP 0
/*#define CSY_TEST */

#if DEBUG_MTP
#define DEBUG_MTP_SETUP
#define DEBUG_MTP_READ
#define DEBUG_MTP_WRITE

#else
#undef DEBUG_MTP_SETUP
#undef DEBUG_MTP_READ
#undef DEBUG_MTP_WRITE
#endif

/*#define DEBUG_MTP_SETUP*/
/*#define DEBUG_MTP_READ*/
/*#define DEBUG_MTP_WRITE*/

#ifdef DEBUG_MTP_SETUP
#define DEBUG_MTPB(fmt, args...) printk(fmt, ##args)
#else
#define DEBUG_MTPB(fmt, args...) do {} while (0)
#endif

#ifdef DEBUG_MTP_READ
#define DEBUG_MTPR(fmt, args...) printk(fmt, ##args)
#else
#define DEBUG_MTPR(fmt, args...) do {} while (0)
#endif
#ifdef DEBUG_MTP_WRITE
#define DEBUG_MTPW(fmt, args...) printk(fmt, ##args)
#else
#define DEBUG_MTPW(fmt, args...) do {} while (0)
#endif
/*-------------------------------------------------------------------------*/

#define MTPG_BULK_BUFFER_SIZE	32768
#define MTPG_INTR_BUFFER_SIZE	28

/* number of rx and tx requests to allocate */
#define MTPG_RX_REQ_MAX				8
#define MTPG_MTPG_TX_REQ_MAX		8
#define MTPG_INTR_REQ_MAX	5

/* ID for Microsoft MTP OS String */
#define MTPG_OS_STRING_ID   0xEE

#define INTR_BUFFER_SIZE           28

#define MAX_INST_NAME_LEN          40

#define DRIVER_NAME		 "usb_mtp_gadget"
#define DRIVER_NAME_PTP "ptp"


#define MAX_GUID_SIZE	0x28
static const char mtpg_longname[] =	"mtp";
static const char shortname[] = DRIVER_NAME;
static int mtp_ctrlreq_configfs(struct usb_function *f,
				const struct usb_ctrlrequest *ctrl);

/* MTP Device Structure*/
struct mtpg_dev {
	struct usb_function *bound_function;
	struct miscdevice misc;
	struct kref ref;
	unsigned int instances;
	struct rw_semaphore io_lock;
	struct mutex reply_lock;
	struct usb_request *reply;
	bool reply_queued;
	u16 setup_length;
	u8 interface_id;
	u8 setup_code;
	struct pid *pid;
	char guid[MAX_GUID_SIZE + 1];
	struct usb_composite_dev *cdev;
	struct usb_gadget *gadget;

	spinlock_t		lock;

	u8			config;
	int			online;
	int			error;
	struct list_head	tx_idle;
	struct list_head	rx_idle;
	struct list_head	rx_done;
	struct list_head	intr_idle;
	wait_queue_head_t	read_wq;
	wait_queue_head_t	write_wq;
	wait_queue_head_t	intr_wq;

	struct usb_request	*read_req;
	unsigned char		*read_buf;
	unsigned		read_count;

	struct usb_ep		*bulk_in;
	struct usb_ep		*bulk_out;
	struct usb_ep		*int_in;
	struct usb_request	*notify_req;

	atomic_t		read_excl;
	atomic_t		write_excl;
	atomic_t		ioctl_excl;
	atomic_t		open_excl;
	atomic_t		wintfd_excl;
	char cancel_io_buf[USB_PTPREQUEST_CANCELIO_SIZE+1];
	int cancel_io;
};

/* Samsung userspace opens one misc device for both function names. */
static DEFINE_MUTEX(mtpg_lock);
static struct mtpg_dev    *the_mtpg;

/* Three full-speed and high-speed endpoint descriptors: bulk-in, bulk-out,
 * and interrupt-in. */

static struct usb_interface_descriptor mtpg_interface_desc = {
	.bLength                = USB_DT_INTERFACE_SIZE,
	.bDescriptorType        = USB_DT_INTERFACE,
	.bInterfaceNumber       = 0,
	.bNumEndpoints          = 3,
	.bInterfaceClass        = USB_CLASS_STILL_IMAGE,
	.bInterfaceSubClass     = 1,
	.bInterfaceProtocol     = 1,
};

static struct usb_interface_descriptor ptp_interface_desc = {
	.bLength                = USB_DT_INTERFACE_SIZE,
	.bDescriptorType        = USB_DT_INTERFACE,
	.bInterfaceNumber       = 0,
	.bNumEndpoints          = 3,
	.bInterfaceClass        = USB_CLASS_STILL_IMAGE,
	.bInterfaceSubClass     = 1,
	.bInterfaceProtocol     = 1,
};

static struct usb_endpoint_descriptor mtpg_superspeed_in_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_IN,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = __constant_cpu_to_le16(1024),
};

static struct usb_endpoint_descriptor mtpg_superspeed_out_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_OUT,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = __constant_cpu_to_le16(1024),
};

static struct usb_ss_ep_comp_descriptor mtpg_superspeed_bulk_comp_desc = {
	.bLength =              sizeof(mtpg_superspeed_bulk_comp_desc),
	.bDescriptorType =      USB_DT_SS_ENDPOINT_COMP,

	/* the following 2 values can be tweaked if necessary */
	.bMaxBurst =         15,
	/* .bmAttributes =      0, */
};

static struct usb_endpoint_descriptor fs_mtpg_in_desc = {
	.bLength =		USB_DT_ENDPOINT_SIZE,
	.bDescriptorType =	USB_DT_ENDPOINT,
	.bEndpointAddress =	USB_DIR_IN,
	.bmAttributes =		USB_ENDPOINT_XFER_BULK,
	/* wMaxPacketSize set by autoconfiguration */
};

static struct usb_endpoint_descriptor fs_mtpg_out_desc = {
	.bLength =		USB_DT_ENDPOINT_SIZE,
	.bDescriptorType =	USB_DT_ENDPOINT,
	.bEndpointAddress =	USB_DIR_OUT,
	.bmAttributes =		USB_ENDPOINT_XFER_BULK,
	/* wMaxPacketSize set by autoconfiguration */
};

static struct usb_endpoint_descriptor int_fs_notify_desc = {
	.bLength =		USB_DT_ENDPOINT_SIZE,
	.bDescriptorType =	USB_DT_ENDPOINT,
	.bEndpointAddress =	USB_DIR_IN,
	.bmAttributes =		USB_ENDPOINT_XFER_INT,
	.wMaxPacketSize	= __constant_cpu_to_le16(MTPG_INTR_BUFFER_SIZE),
	.bInterval =		6,
};

static struct usb_descriptor_header *fs_mtpg_desc[] = {
	(struct usb_descriptor_header *) &mtpg_interface_desc,
	(struct usb_descriptor_header *) &fs_mtpg_in_desc,
	(struct usb_descriptor_header *) &fs_mtpg_out_desc,
	(struct usb_descriptor_header *) &int_fs_notify_desc,
	NULL,
};

static struct usb_endpoint_descriptor hs_mtpg_in_desc = {
	.bLength =		USB_DT_ENDPOINT_SIZE,
	.bDescriptorType =	USB_DT_ENDPOINT,
	/*bEndpointAddress copied from fs_mtpg_in_desc
			during mtpg_function_bind()*/
	.bmAttributes =		USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize =	__constant_cpu_to_le16(512),
};

static struct usb_endpoint_descriptor hs_mtpg_out_desc = {
	.bLength =		USB_DT_ENDPOINT_SIZE,
	.bDescriptorType =	USB_DT_ENDPOINT,
	/*bEndpointAddress copied from fs_mtpg_out_desc
			during mtpg_function_bind()*/
	.bmAttributes =		USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize =	__constant_cpu_to_le16(512),
	.bInterval =		1,	/* NAK every 1 uframe */
};

static struct usb_endpoint_descriptor int_hs_notify_desc = {
	.bLength =		USB_DT_ENDPOINT_SIZE,
	.bDescriptorType =	USB_DT_ENDPOINT,
	.bEndpointAddress =	USB_DIR_IN,
	.bmAttributes =		USB_ENDPOINT_XFER_INT,
	.wMaxPacketSize = __constant_cpu_to_le16(MTPG_INTR_BUFFER_SIZE),
	.bInterval =		6,
};

static struct usb_ss_ep_comp_descriptor ss_intr_notify_desc = {
	.bLength =		sizeof(ss_intr_notify_desc),
	.bDescriptorType =	USB_DT_SS_ENDPOINT_COMP,

	/* the following 3 values can be tweaked if necessary */
	/* .bMaxBurst =		0, */
	/* .bmAttributes =	0, */
	.wBytesPerInterval =	__constant_cpu_to_le16(MTPG_INTR_BUFFER_SIZE),
};

/* In VZW Models size of MTU is fixed using Devguru AVD Descriptor */

struct usb_mtp_avd_descriptor {
	__u8	bLength;
	__u8	bDescriptorType;
	__u8	bDescriptorSubType;

	__u16	bDAU1_Type;
	__u16	bDAU1_Length;
	__u8	bDAU1_Value;
} __attribute__ ((packed));

static struct usb_mtp_avd_descriptor mtp_avd_descriptor = {
	.bLength            =   0x08,
	.bDescriptorType    =   0x24,
	.bDescriptorSubType =   0x80,

	/* First DAU = MTU Size */
	.bDAU1_Type         =   0x000C,
	.bDAU1_Length       =   0x0001,
	.bDAU1_Value	= 0x01,
};

static struct usb_descriptor_header *ss_mtpg_descs[] = {
	(struct usb_descriptor_header *) &mtpg_interface_desc,
	(struct usb_descriptor_header *) &mtpg_superspeed_in_desc,
	(struct usb_descriptor_header *) &mtpg_superspeed_bulk_comp_desc,
	(struct usb_descriptor_header *) &mtpg_superspeed_out_desc,
	(struct usb_descriptor_header *) &mtpg_superspeed_bulk_comp_desc,
	(struct usb_descriptor_header *) &int_hs_notify_desc,
	(struct usb_descriptor_header *) &ss_intr_notify_desc,
	(struct usb_descriptor_header *) &mtp_avd_descriptor,
	NULL,
};

static struct usb_descriptor_header *hs_mtpg_desc[] = {
	(struct usb_descriptor_header *) &mtpg_interface_desc,
	(struct usb_descriptor_header *) &hs_mtpg_in_desc,
	(struct usb_descriptor_header *) &hs_mtpg_out_desc,
	(struct usb_descriptor_header *) &int_hs_notify_desc,
	(struct usb_descriptor_header *) &mtp_avd_descriptor,
	NULL
};


static struct usb_descriptor_header *ss_ptpg_descs[] = {
	(struct usb_descriptor_header *) &ptp_interface_desc,
	(struct usb_descriptor_header *) &mtpg_superspeed_in_desc,
	(struct usb_descriptor_header *) &mtpg_superspeed_bulk_comp_desc,
	(struct usb_descriptor_header *) &mtpg_superspeed_out_desc,
	(struct usb_descriptor_header *) &mtpg_superspeed_bulk_comp_desc,
	(struct usb_descriptor_header *) &int_hs_notify_desc,
	(struct usb_descriptor_header *) &ss_intr_notify_desc,
	(struct usb_descriptor_header *) &mtp_avd_descriptor,
	NULL,
};


static struct usb_descriptor_header *fs_ptp_descs[] = {
	(struct usb_descriptor_header *) &ptp_interface_desc,
	(struct usb_descriptor_header *) &fs_mtpg_in_desc,
	(struct usb_descriptor_header *) &fs_mtpg_out_desc,
	(struct usb_descriptor_header *) &int_fs_notify_desc,
	(struct usb_descriptor_header *) &mtp_avd_descriptor,
	NULL,
};

static struct usb_descriptor_header *hs_ptp_descs[] = {
	(struct usb_descriptor_header *) &ptp_interface_desc,
	(struct usb_descriptor_header *) &hs_mtpg_in_desc,
	(struct usb_descriptor_header *) &hs_mtpg_out_desc,
	(struct usb_descriptor_header *) &int_hs_notify_desc,
	(struct usb_descriptor_header *) &mtp_avd_descriptor,
	NULL,
};

/* string IDs are assigned dynamically */
#define F_MTP_IDX			0
#define STRING_PRODUCT_IDX		1
#define STRING_SERIAL_IDX		2

/* default serial number takes at least two packets */
static const char serial[] = "0123456789.0123456789.0123456789";

static struct usb_string strings_dev_mtp[] = {
	[F_MTP_IDX].s = "MTP",
	[STRING_PRODUCT_IDX].s = mtpg_longname,
	[STRING_SERIAL_IDX].s = serial,
	{  },			/* end of list */
};

static struct usb_gadget_strings stringtab_mtp = {
	.language	= 0x0409,	/* en-us */
	.strings	= strings_dev_mtp,
};

static struct usb_gadget_strings *mtpg_dev_strings[] = {
	&stringtab_mtp,
	NULL,
};

/* Microsoft MTP OS String */
static u8 mtpg_os_string[] = {
	18, /* sizeof(mtpg_os_string) */
	USB_DT_STRING,
	/* Signature field: "MSFT100" */
	'M', 0, 'S', 0, 'F', 0, 'T', 0, '1', 0, '0', 0, '0', 0,
	/* vendor code */
	1,
	/* padding */
	0
};

/* Microsoft Extended Configuration Descriptor Header Section */
struct mtpg_ext_config_desc_header {
	__le32	dwLength;
	__u16	bcdVersion;
	__le16	wIndex;
	__u8	bCount;
	__u8	reserved[7];
};

/* Microsoft Extended Configuration Descriptor Function Section */
struct mtpg_ext_config_desc_function {
	__u8	bFirstInterfaceNumber;
	__u8	bInterfaceCount;
	__u8	compatibleID[8];
	__u8	subCompatibleID[8];
	__u8	reserved[6];
};

/* MTP Extended Configuration Descriptor */
static const struct {
	struct mtpg_ext_config_desc_header	header;
	struct mtpg_ext_config_desc_function	function;
} mtpg_ext_config_desc = {
	.header = {
		.dwLength = __constant_cpu_to_le32
					(sizeof(mtpg_ext_config_desc)),
		.bcdVersion = __constant_cpu_to_le16(0x0100),
		.wIndex = __constant_cpu_to_le16(4),
		.bCount = __constant_cpu_to_le16(1),
	},
	.function = {
		.bFirstInterfaceNumber = 0,
		.bInterfaceCount = 1,
		.compatibleID = { 'M', 'T', 'P' },
	},
};

struct mtp_instance {
	struct usb_function_instance func_inst;
	struct config_group *os_desc_group;
	const char *name;
	struct mtpg_dev *dev;
	char mtp_ext_compat_id[16];
	struct usb_os_desc mtp_os_desc;
};

/* -------------------------------------------------------------------------
 *	Main Functionalities Start!
 * ------------------------------------------------------------------------- */
static struct mtp_instance *to_fi_mtp(struct usb_function_instance *fi)
{
	return container_of(fi, struct mtp_instance, func_inst);
}

static struct mtpg_dev *mtpg_func_to_dev(struct usb_function *f)
{
	return to_fi_mtp(f->fi)->dev;
}

static inline int _lock(atomic_t *excl)
{

	DEBUG_MTPB("[%s] \tline = [%d]\n", __func__, __LINE__);

	if (atomic_inc_return(excl) == 1) {
		return 0;
	} else {
		atomic_dec(excl);
		return -1;
	}
}

static inline void _unlock(atomic_t *excl)
{
	atomic_dec(excl);
}

/* add a request to the tail of a list */
static void mtpg_req_put(struct mtpg_dev *dev, struct list_head *head,
						struct usb_request *req)
{
	unsigned long flags;

	DEBUG_MTPB("[%s] \tline = [%d]\n", __func__, __LINE__);

	spin_lock_irqsave(&dev->lock, flags);
	list_add_tail(&req->list, head);
	spin_unlock_irqrestore(&dev->lock, flags);
}

static ssize_t guid_show(struct device *device,
			 struct device_attribute *attr, char *buf)
{
	struct miscdevice *misc = dev_get_drvdata(device);
	struct mtpg_dev *dev = container_of(misc, struct mtpg_dev, misc);
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	memcpy(buf, dev->guid, MAX_GUID_SIZE);
	spin_unlock_irqrestore(&dev->lock, flags);

	return MAX_GUID_SIZE;
}

static ssize_t guid_store(struct device *device,
			  struct device_attribute *attr, const char *buf, size_t size)
{
	struct miscdevice *misc = dev_get_drvdata(device);
	struct mtpg_dev *dev = container_of(misc, struct mtpg_dev, misc);
	unsigned long flags;

	if (size > MAX_GUID_SIZE)
		return -EINVAL;

	spin_lock_irqsave(&dev->lock, flags);
	memset(dev->guid, 0, sizeof(dev->guid));
	memcpy(dev->guid, buf, size);
	spin_unlock_irqrestore(&dev->lock, flags);

	return size;
}

static DEVICE_ATTR_RW(guid);

static struct attribute *mtpg_attrs[] = {
	&dev_attr_guid.attr,
	NULL,
};
ATTRIBUTE_GROUPS(mtpg);

/* remove a request from the head of a list */
static struct usb_request *mtpg_req_get(struct mtpg_dev *dev,
						struct list_head *head)
{
	unsigned long flags;
	struct usb_request *req;

	DEBUG_MTPB("[%s] \tline = [%d]\n", __func__, __LINE__);

	spin_lock_irqsave(&dev->lock, flags);
	if (list_empty(head)) {
		req = 0;
	} else {
		req = list_first_entry(head, struct usb_request, list);
		list_del(&req->list);
	}
	spin_unlock_irqrestore(&dev->lock, flags);

	return req;
}

static int mtp_send_signal(struct mtpg_dev *dev, int value)
{
	struct kernel_siginfo info;
	struct task_struct *task;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&dev->lock, flags);
	task = get_pid_task(dev->pid, PIDTYPE_PID);
	spin_unlock_irqrestore(&dev->lock, flags);
	if (!task)
		return -ENODEV;

	clear_siginfo(&info);
	info.si_signo = SIG_SETUP;
	info.si_code = SI_QUEUE;
	info.si_int = value;
	ret = send_sig_info(SIG_SETUP, &info, task);
	put_task_struct(task);

	return ret;
}

static void mtpg_set_pid(struct mtpg_dev *dev, struct pid *pid)
{
	struct pid *old;
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	old = dev->pid;
	dev->pid = pid;
	spin_unlock_irqrestore(&dev->lock, flags);
	put_pid(old);
}

static void mtpg_free_device(struct kref *ref)
{
	struct mtpg_dev *dev = container_of(ref, struct mtpg_dev, ref);

	kfree(dev);
}

static int mtpg_open(struct inode *ip, struct file *fp)
{
	struct mtpg_dev *dev = container_of(fp->private_data, struct mtpg_dev, misc);

	if (_lock(&dev->open_excl))
		return -EBUSY;

	kref_get(&dev->ref);
	fp->private_data = dev;
	return stream_open(ip, fp);
}

static ssize_t mtpg_read_locked(struct file *fp, char __user *buf,
				size_t count, loff_t *pos)
{
	struct mtpg_dev *dev = fp->private_data;
	struct usb_request *req;
	int r = count, xfer;
	int ret;

//	DEBUG_MTPR("[%s] and count = (%d)\n", __func__, count);

	if (_lock(&dev->read_excl))
		return -EBUSY;

	while (!(READ_ONCE(dev->online) || READ_ONCE(dev->error))) {
		DEBUG_MTPR("[%s] and line is = %d\n", __func__, __LINE__);
		ret = wait_event_interruptible(dev->read_wq,
			(READ_ONCE(dev->online) || READ_ONCE(dev->error)));
		if (ret < 0) {
			_unlock(&dev->read_excl);
			pr_info("[%s]line is = %d,mtp_read ret<0\n",
							__func__, __LINE__);
			return ret;
		}
	}

	while (count > 0) {
		DEBUG_MTPR("[%s] and line is = %d\n", __func__, __LINE__);

		if (READ_ONCE(dev->error)) {
			r = -EIO;
			pr_err("[%s]\t%d:dev->error so break r=%d\n",
						__func__, __LINE__, r);
			break;
		}

		/* if we have idle read requests, get them queued */
		DEBUG_MTPR("[%s]\t%d: get request\n", __func__, __LINE__);
		while ((req = mtpg_req_get(dev, &dev->rx_idle))) {
requeue_req:
			req->length = MTPG_BULK_BUFFER_SIZE;
			DEBUG_MTPR("[%s]\t%d:usb-ep-queue\n",
						__func__, __LINE__);
			ret = usb_ep_queue(dev->bulk_out, req, GFP_ATOMIC);

			DEBUG_MTPR("[%s]\t%d:Endpoint: %s\n",
				__func__, __LINE__, dev->bulk_out->name);

			if (ret < 0) {
				r = -EIO;
				WRITE_ONCE(dev->error, 1);
				mtpg_req_put(dev, &dev->rx_idle, req);
				pr_err("[%s]line[%d]FAIL ret=%d, r=%d\n",
						__func__, __LINE__, ret, r);
				goto fail;
			} else {
				DEBUG_MTPR("[%s]rx req queue%p\n",
							 __func__, req);
			}
		}

		DEBUG_MTPR("[%s]\t%d:read_count = %d\n",
				__func__, __LINE__, dev->read_count);

		/* if we have data pending, give it to userspace */
		if (dev->read_count > 0) {
			DEBUG_MTPR("[%s]\t%d: read_count = %d\n",
					__func__, __LINE__, dev->read_count);
			if (dev->read_count < count)
				xfer = dev->read_count;
			else
				xfer = count;

			DEBUG_MTPR("[%s]copy_to_user 0x%x bytes on EP %p\n",
				__func__, dev->read_count, dev->bulk_out);

			if (copy_to_user(buf, dev->read_buf, xfer)) {
				r = -EFAULT;
				pr_err("[%s]%d:cpytouer fail r=%d\n",
						__func__, __LINE__, r);
				break;
			}

			dev->read_buf += xfer;
			dev->read_count -= xfer;
			buf += xfer;
			count -= xfer;

			/* if we've emptied the buffer, release the request */
			if (dev->read_count == 0) {
				DEBUG_MTPR("[%s] and line is = %d\n",
							__func__, __LINE__);
				mtpg_req_put(dev, &dev->rx_idle, dev->read_req);
				dev->read_req = 0;
			}

			/*Updating the buffer size and returnung
							from mtpg_read */
			r = xfer;
			DEBUG_MTPR("[%s] \t %d: returning length %d\n",
						__func__, __LINE__, r);
			goto fail;
		}

		/* wait for a request to complete */
		req = 0;
		DEBUG_MTPR("[%s] and line is = %d\n", __func__, __LINE__);
		ret = wait_event_interruptible(dev->read_wq,
				 ((req = mtpg_req_get(dev, &dev->rx_done))
							 || READ_ONCE(dev->error)));
		DEBUG_MTPR("[%s]\t%d: dev->error %d and req = %p\n",
				 __func__, __LINE__, dev->error, req);

		if (req != 0) {
			/* if we got a 0-len one we need to put it back into
			** service.  if we made it the current read req we'd
			** be stuck forever
			*/
			if (req->actual == 0)
				goto requeue_req;

			dev->read_req = req;
			dev->read_count = req->actual;
			dev->read_buf = req->buf;

			DEBUG_MTPR("[%s]\t%d: rx_req=%p req->actual=%d\n",
					__func__, __LINE__, req, req->actual);
		}

		if (ret < 0) {
			r = ret;
			pr_info("[%s]\t%d after ret=%d brk ret=%d\n",
						 __func__, __LINE__, ret, r);
			break;
		}
	}

fail:
	_unlock(&dev->read_excl);
	DEBUG_MTPR("[%s]\t%d: RETURNING Back to USpace r=%d\n",
						 __func__, __LINE__, r);
	return r;

}

static ssize_t mtpg_write_locked(struct file *fp, const char __user *buf,
				 size_t count, loff_t *pos)
{
	struct mtpg_dev *dev = fp->private_data;
	struct usb_request *req = 0;
	int r = count, xfer;
	int ret;


	DEBUG_MTPW("[%s] \t%d ep bulk_out name = %s\n",
			__func__, __LINE__, dev->bulk_out->name);

	if (_lock(&dev->write_excl))
		return -EBUSY;

	while (count > 0) {
		if (READ_ONCE(dev->error)) {
			r = -EIO;
			pr_info("[%s]%d count>0 dev->error so brk\n",
							 __func__, __LINE__);
			break;
		}

		/* get an idle tx request to use */
		req = 0;
		ret = wait_event_interruptible(dev->write_wq,
				((req = mtpg_req_get(dev, &dev->tx_idle))
							|| READ_ONCE(dev->error)));

		if (READ_ONCE(dev->error)) {
			r = -EIO;
			pr_info("[%s]%d dev->error so brk\n",
							 __func__, __LINE__);
			break;
		}

		if (ret < 0) {
			r = ret;
			pr_info("[%s]\t%d ret = %d\n",
						 __func__, __LINE__, r);
			break;
		}

		if (req != 0) {
			if (count > MTPG_BULK_BUFFER_SIZE)
				xfer = MTPG_BULK_BUFFER_SIZE;
			else
				xfer = count;

			DEBUG_MTPW("[%s]\t%d copy_from_user length %d\n",
						__func__, __LINE__, xfer);

			if (copy_from_user(req->buf, buf, xfer)) {
				pr_err("mtpwrite cpyfrmusr error\n");
				r = -EFAULT;
				break;
			}

			req->length = xfer;
			ret = usb_ep_queue(dev->bulk_in, req, GFP_ATOMIC);
			if (ret < 0) {
				WRITE_ONCE(dev->error, 1);
				r = -EIO;
				pr_err("[%s]\t%d ep_que ret=%d brk r=%d\n",
						__func__, __LINE__, ret, r);
				break;
			}

			buf += xfer;
			count -= xfer;

			/* zero this so we don't try to free it on error exit */
			req = 0;
			}
	}

	if (req) {
		DEBUG_MTPW("[%s] \t%d  mtpg_req_put\n", __func__, __LINE__);
		mtpg_req_put(dev, &dev->tx_idle, req);
	}

	_unlock(&dev->write_excl);

	DEBUG_MTPW("[%s]\t%d  RETURN back to USpace r=%d\n",
					 __func__, __LINE__, r);
	return r;
}
/*
static void interrupt_complete(struct usb_ep *ep, struct usb_request *req)
{
	pr_info("Finished Writing Interrupt Data\n");
}
*/
static ssize_t interrupt_write(struct file *fd, const void __user *data,
			       size_t count)
{
	struct mtpg_dev *dev = fd->private_data;
	struct usb_request *req = 0;
	int  ret;

	DEBUG_MTPB("[%s] \tline = [%d]\n", __func__, __LINE__);

	if (count > MTPG_INTR_BUFFER_SIZE)
		return -EINVAL;

	ret = wait_event_interruptible_timeout(dev->intr_wq,
		(READ_ONCE(dev->error) ||
		 (req = mtpg_req_get(dev, &dev->intr_idle))),
						msecs_to_jiffies(1000));

	if (!req)
		return READ_ONCE(dev->error) ? -EIO : (ret < 0 ? ret : -ETIMEDOUT);

	if (copy_from_user(req->buf, data, count)) {
		mtpg_req_put(dev, &dev->intr_idle, req);
		pr_err("[%s]copy from user has failed\n", __func__);
		return -EIO;
	}

	req->length = (unsigned)count;
	/*req->complete = interrupt_complete;*/

	ret = usb_ep_queue(dev->int_in, req, GFP_KERNEL);

	if (ret) {
		pr_err("[%s:%d]\n", __func__, __LINE__);
		mtpg_req_put(dev, &dev->intr_idle, req);
	}

	DEBUG_MTPB("[%s] \tline = [%d] returning ret is %d\\n",
						__func__, __LINE__, ret);
	return ret;
}
static void mtpg_complete_reply(struct usb_ep *ep, struct usb_request *req)
{
	struct mtpg_dev *dev = req->context;
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	dev->reply_queued = false;
	spin_unlock_irqrestore(&dev->lock, flags);
}

static int mtpg_reply(struct mtpg_dev *dev, u8 expected, const void *buf, size_t len)
{
	struct usb_request *req = dev->reply;
	unsigned long flags;
	int ret = -EAGAIN;

	mutex_lock(&dev->reply_lock);
	spin_lock_irqsave(&dev->lock, flags);
	if (dev->reply_queued || (expected && dev->setup_code != expected))
		goto unlock;
	if (!expected && dev->setup_code != USB_PTPREQUEST_GETSTATUS &&
	    dev->setup_code != USB_PTPREQUEST_GETEVENT)
		goto unlock;
	dev->setup_code = 0;
	req->length = min_t(size_t, dev->setup_length, len);
	req->zero = req->length < dev->setup_length;
	dev->reply_queued = true;
	spin_unlock_irqrestore(&dev->lock, flags);

	if (req->length)
		memcpy(req->buf, buf, req->length);
	ret = usb_ep_queue(dev->cdev->gadget->ep0, req, GFP_KERNEL);
	if (ret)
		mtpg_complete_reply(dev->cdev->gadget->ep0, req);

	mutex_unlock(&dev->reply_lock);
	return ret;

unlock:
	spin_unlock_irqrestore(&dev->lock, flags);
	mutex_unlock(&dev->reply_lock);
	return ret;
}

static long mtpg_ioctl_locked(struct file *fd, unsigned int code, unsigned long arg,
			      bool compat)
{
	struct mtpg_dev		*dev = fd->private_data;
	struct usb_composite_dev *cdev;
	struct usb_request	*req;
	int status = 0;
	int ret_value = 0;
	int max_pkt = 0;
	const void __user *data;
	u8 buf[USB_PTPREQUEST_GETSTATUS_SIZE];
	unsigned long flags;

	cdev = dev->cdev;
	if (!cdev) {
		pr_err("usb: %s cdev not ready\n", __func__);
		return -EAGAIN;
	}

	DEBUG_MTPB("[%s] \tline = [%d]\n", __func__, __LINE__);

	switch (code) {
	case MTP_ONLY_ENABLE:
		pr_info("[%s:%d] MTP_ONLY_ENABLE ioctl:\n",
							 __func__, __LINE__);
		if (dev->cdev && dev->cdev->gadget) {
			usb_gadget_disconnect(cdev->gadget);
			pr_info("[%s:%d] B4 disconectng gadget\n",
							__func__, __LINE__);
			msleep(400);
			usb_gadget_connect(cdev->gadget);
			pr_info("[%s:%d] after usb_gadget_connect\n",
							__func__, __LINE__);
		}
		status = 10;
		pr_info("[%s:%d] MTP_ONLY_ENABLE clearing error 0\n",
							__func__, __LINE__);
		break;
	case MTP_DISABLE:
		/*mtp_function_enable(mtp_disable_desc);*/
		usb_gadget_disconnect(cdev->gadget);
		msleep(5);
		usb_gadget_connect(cdev->gadget);
		break;
	case MTP_CLEAR_HALT:
		status = usb_ep_clear_halt(dev->bulk_in);
		ret_value = usb_ep_clear_halt(dev->bulk_out);
		return status ? status : ret_value;
	case MTP_WRITE_INT_DATA:
#ifdef CONFIG_COMPAT
		if (compat) {
			struct {
				compat_size_t length;
				compat_uptr_t data;
			} event;

			if (copy_from_user(&event, compat_ptr(arg), sizeof(event)))
				return -EFAULT;
			data = compat_ptr(event.data);
		} else
#endif
		{
			struct mtp_event event;

			if (copy_from_user(&event, (void __user *)arg, sizeof(event)))
				return -EFAULT;
			data = event.data;
		}
		ret_value = interrupt_write(fd, data, MTP_MAX_PACKET_LEN_FROM_APP);
		return ret_value < 0 ? ret_value : MTP_MAX_PACKET_LEN_FROM_APP;

	case GET_SETUP_DATA:
		spin_lock_irqsave(&dev->lock, flags);
		memcpy(buf, dev->cancel_io_buf, USB_PTPREQUEST_CANCELIO_SIZE);
		spin_unlock_irqrestore(&dev->lock, flags);
		if (copy_to_user((void __user *)arg, buf, USB_PTPREQUEST_CANCELIO_SIZE))
			return -EFAULT;
		return 0;

	case SEND_RESET_ACK:
		return mtpg_reply(dev, USB_PTPREQUEST_RESET, NULL, 0);

	case SET_SETUP_DATA:
		if (copy_from_user(buf, (void __user *)arg, sizeof(buf)))
			return -EFAULT;
		return mtpg_reply(dev, 0, buf, min_t(size_t, buf[0], sizeof(buf)));

	case SET_ZLP_DATA:
		/*req->zero = 1;*/
		req = mtpg_req_get(dev, &dev->tx_idle);
		if (!req) {
			pr_info("[%s] Failed to get ZLP_DATA\n",
						 __func__);
			return -EAGAIN;
		}
		req->length = 0;
		status = usb_ep_queue(dev->bulk_in, req, GFP_ATOMIC);
		if (status < 0) {
			mtpg_req_put(dev, &dev->tx_idle, req);
			pr_err("[%s]usbepqueue line=[%d]\n",
							 __func__, __LINE__);
		} else {
			pr_info("%sZLPstatus=%d\tline=%d\n",
						__func__, __LINE__, status);
			status = 20;
		}
		break;

	case GET_HIGH_FULL_SPEED:
		pr_info("[%s]GET_HIGH_FULLSPEED line=[%d]\n",
							 __func__, __LINE__);
		max_pkt = dev->bulk_in->maxpacket;
		pr_info("[%s] line = %d max_pkt = [%d]\n",
						 __func__, __LINE__, max_pkt);
		status = max_pkt;
		break;
	case MTP_VBUS_DISABLE:
		pr_info("[%s] line=[%d]\n", __func__, __LINE__);
		if (dev->cdev && dev->cdev->gadget) {
			usb_gadget_vbus_disconnect(cdev->gadget);
			pr_info("Restricted policy so disconnecting mtp gadget\n");
		}
		break;
	default:
		status = -ENOTTY;
	}
	return status;
}

static ssize_t mtpg_read(struct file *file, char __user *buf, size_t count,
			 loff_t *pos)
{
	struct mtpg_dev *dev = file->private_data;
	ssize_t ret = -ENODEV;

	if (!count)
		return 0;

	down_read(&dev->io_lock);
	if (dev->cdev)
		ret = mtpg_read_locked(file, buf, count, pos);
	up_read(&dev->io_lock);

	return ret;
}

static ssize_t mtpg_write(struct file *file, const char __user *buf, size_t count,
			  loff_t *pos)
{
	struct mtpg_dev *dev = file->private_data;
	ssize_t ret = -ENODEV;

	down_read(&dev->io_lock);
	if (dev->cdev && READ_ONCE(dev->online))
		ret = mtpg_write_locked(file, buf, count, pos);
	up_read(&dev->io_lock);

	return ret;
}

static long mtpg_ioctl_common(struct file *file, unsigned int cmd,
			      unsigned long arg, bool compat)
{
	struct mtpg_dev *dev = file->private_data;
	long ret;

	if (cmd == SET_MTP_USER_PID) {
		struct task_struct *task;
		struct pid *pid = find_get_pid(arg);

		task = get_pid_task(pid, PIDTYPE_PID);
		if (!task) {
			put_pid(pid);
			return -ESRCH;
		}
		if (!same_thread_group(task, current)) {
			put_task_struct(task);
			put_pid(pid);
			return -EPERM;
		}
		put_task_struct(task);
		mtpg_set_pid(dev, pid);
		return 0;
	}

	down_read(&dev->io_lock);
	ret = mtpg_ioctl_locked(file, cmd, arg, compat);
	up_read(&dev->io_lock);

	return ret;
}

static long mtpg_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return mtpg_ioctl_common(file, cmd, arg, false);
}

#ifdef CONFIG_COMPAT
static long mtpg_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return mtpg_ioctl_common(file, cmd, cmd == SET_MTP_USER_PID ? arg :
				 (unsigned long)compat_ptr(arg), true);
}
#endif

static int mtpg_release_device(struct inode *ip, struct file *fp)
{
	struct mtpg_dev *dev = fp->private_data;

	mtpg_set_pid(dev, NULL);
	_unlock(&dev->open_excl);
	kref_put(&dev->ref, mtpg_free_device);
	return 0;
}

static const struct file_operations mtpg_fops = {
	.owner = THIS_MODULE,
	.read = mtpg_read,
	.write = mtpg_write,
	.open = mtpg_open,
	.unlocked_ioctl = mtpg_ioctl,
	.release = mtpg_release_device,
#ifdef CONFIG_COMPAT
	.compat_ioctl = mtpg_compat_ioctl,
#endif
};

static void mtpg_request_free(struct usb_request *req, struct usb_ep *ep)
{

	DEBUG_MTPB("[%s] \tline = [%d]\n", __func__, __LINE__);
	if (req) {
		kfree(req->buf);
		usb_ep_free_request(ep, req);
	}
}

static struct usb_request *mtpg_request_new(struct usb_ep *ep, int buffer_size)
{

	struct usb_request *req = usb_ep_alloc_request(ep, GFP_KERNEL);

	DEBUG_MTPB("[%s] \tline = [%d]\n", __func__, __LINE__);
	if (!req) {
		pr_err("[%s]\tline %d ERROR\n", __func__, __LINE__);
		return NULL;
	}

	/* now allocate buffers for the requests */
	req->buf = kmalloc(buffer_size, GFP_KERNEL);
	if (!req->buf) {
		usb_ep_free_request(ep, req);
		return NULL;
	}

	return req;
}

static void mtpg_complete_in(struct usb_ep *ep, struct usb_request *req)
{
	struct mtpg_dev *dev = req->context;

	DEBUG_MTPB("[%s]\t %d req->status is = %d\n",
			__func__, __LINE__, req->status);

	if (req->status != 0) {
		WRITE_ONCE(dev->error, 1);
		/* For SHUTDOWN case, */
		/* USB function should stop all operations */
		if (req->status == -ESHUTDOWN)
			dev->cancel_io = 1;
	}

	mtpg_req_put(dev, &dev->tx_idle, req);
	wake_up(&dev->write_wq);
}

static void mtpg_complete_out(struct usb_ep *ep, struct usb_request *req)
{
	struct mtpg_dev *dev = req->context;

	DEBUG_MTPB("[%s]\tline = [%d]req->status is = %d\n",
				__func__, __LINE__, req->status);
	if (req->status != 0) {
		WRITE_ONCE(dev->error, 1);
		/* For SHUTDOWN case, */
		/* USB function should stop all operations */
		if (req->status == -ESHUTDOWN)
			dev->cancel_io = 1;
		DEBUG_MTPB("[%s]\t%d dev->error is=%d for rx_idle\n",
					 __func__, __LINE__, dev->error);
		mtpg_req_put(dev, &dev->rx_idle, req);
	} else {
		DEBUG_MTPB("[%s]\t%d for rx_done\n", __func__, __LINE__);
		mtpg_req_put(dev, &dev->rx_done, req);
	}
	wake_up(&dev->read_wq);
}

static void mtpg_complete_intr(struct usb_ep *ep, struct usb_request *req)
{
	struct mtpg_dev *dev = req->context;
	/*pr_info("[%s]\tline = [%d]\n", __func__, __LINE__);*/

	if (req->status != 0)
		WRITE_ONCE(dev->error, 1);

	mtpg_req_put(dev, &dev->intr_idle, req);

	wake_up(&dev->intr_wq);
}
static void mtpg_free_requests(struct mtpg_dev *dev)
{
	struct usb_request *req;

	while ((req = mtpg_req_get(dev, &dev->rx_idle)))
		mtpg_request_free(req, dev->bulk_out);
	while ((req = mtpg_req_get(dev, &dev->rx_done)))
		mtpg_request_free(req, dev->bulk_out);
	mtpg_request_free(dev->read_req, dev->bulk_out);
	dev->read_req = NULL;
	dev->read_count = 0;

	while ((req = mtpg_req_get(dev, &dev->tx_idle)))
		mtpg_request_free(req, dev->bulk_in);
	while ((req = mtpg_req_get(dev, &dev->intr_idle)))
		mtpg_request_free(req, dev->int_in);
}

static void mtpg_wake_io(struct mtpg_dev *dev)
{
	wake_up_all(&dev->read_wq);
	wake_up_all(&dev->write_wq);
	wake_up_all(&dev->intr_wq);
}

static void mtpg_function_unbind(struct usb_configuration *c, struct usb_function *f)
{
	struct mtpg_dev *dev = mtpg_func_to_dev(f);

	WRITE_ONCE(dev->online, 0);
	WRITE_ONCE(dev->error, 1);
	mtpg_wake_io(dev);
	down_write(&dev->io_lock);
	mtpg_free_requests(dev);
	usb_free_all_descriptors(f);
	usb_ep_dequeue(c->cdev->gadget->ep0, dev->reply);
	mtpg_request_free(dev->reply, c->cdev->gadget->ep0);
	dev->reply = NULL;
	dev->reply_queued = false;
	dev->bound_function = NULL;
	dev->cdev = NULL;
	dev->bulk_in = NULL;
	dev->bulk_out = NULL;
	dev->int_in = NULL;
	up_write(&dev->io_lock);
}

static int
mtpg_function_bind(struct usb_configuration *c, struct usb_function *f)
{
	struct usb_composite_dev *cdev	= c->cdev;
	struct mtpg_dev	*mtpg	= mtpg_func_to_dev(f);
	struct usb_request	*req;
	struct usb_ep		*ep;
	int			i, id;
	int status;
	bool ptp = !strcmp(f->name, DRIVER_NAME_PTP);
	struct usb_interface_descriptor *intf = ptp ? &ptp_interface_desc : &mtpg_interface_desc;

	down_write(&mtpg->io_lock);
	if (mtpg->bound_function) {
		status = -EBUSY;
		goto unlock;
	}
	id = usb_interface_id(c, f);
	if (id < 0) {
		status = id;
		goto unlock;
	}
	intf->bInterfaceNumber = id;

	status = usb_string_id(cdev);
	if (status < 0)
		goto unlock;
	strings_dev_mtp[F_MTP_IDX].id = status;
	intf->iInterface = status;

	/* Autoconfig writes addresses and packet sizes into its templates. */
	fs_mtpg_in_desc.bEndpointAddress = USB_DIR_IN;
	fs_mtpg_in_desc.wMaxPacketSize = 0;
	fs_mtpg_out_desc.bEndpointAddress = USB_DIR_OUT;
	fs_mtpg_out_desc.wMaxPacketSize = 0;
	int_fs_notify_desc.bEndpointAddress = USB_DIR_IN;
	ep = usb_ep_autoconfig(cdev->gadget, &fs_mtpg_in_desc);
	if (!ep) {
		pr_err("[%s]Error usb_ep_autoconfig IN\n", __func__);
		goto autoconf_fail;
	}
	mtpg->bulk_in = ep;

	ep = usb_ep_autoconfig(cdev->gadget, &fs_mtpg_out_desc);
	if (!ep) {
		pr_err("[%s]Error usb_ep_autoconfig OUT\n", __func__);
		goto autoconf_fail;
	}
	mtpg->bulk_out = ep;

	/* Interrupt Support for MTP */
	ep = usb_ep_autoconfig(cdev->gadget, &int_fs_notify_desc);
	if (!ep) {
		pr_err("[%s]Error usb_ep_autoconfig INT\n", __func__);
		goto autoconf_fail;
	}
	mtpg->int_in = ep;

	for (i = 0; i < MTPG_INTR_REQ_MAX; i++) {
		req = mtpg_request_new(mtpg->int_in, MTPG_INTR_BUFFER_SIZE);
		if (!req)
			goto out;
		req->context = mtpg;
		req->complete = mtpg_complete_intr;
		mtpg_req_put(mtpg, &mtpg->intr_idle, req);
	}
	for (i = 0; i < MTPG_RX_REQ_MAX; i++) {
		req = mtpg_request_new(mtpg->bulk_out, MTPG_BULK_BUFFER_SIZE);
		if (!req)
			goto out;
		req->context = mtpg;
		req->complete = mtpg_complete_out;
		mtpg_req_put(mtpg, &mtpg->rx_idle, req);
	}

	for (i = 0; i < MTPG_MTPG_TX_REQ_MAX; i++) {
		req = mtpg_request_new(mtpg->bulk_in, MTPG_BULK_BUFFER_SIZE);
		if (!req)
			goto out;
		req->context = mtpg;
		req->complete = mtpg_complete_in;
		mtpg_req_put(mtpg, &mtpg->tx_idle, req);
	}

	if (gadget_is_dualspeed(cdev->gadget)) {

		DEBUG_MTPB("[%s]\tdual speed line = [%d]\n",
						__func__, __LINE__);

		/* Assume endpoint addresses are the same for both speeds */
		hs_mtpg_in_desc.bEndpointAddress =
				fs_mtpg_in_desc.bEndpointAddress;
		hs_mtpg_out_desc.bEndpointAddress =
				fs_mtpg_out_desc.bEndpointAddress;
		int_hs_notify_desc.bEndpointAddress =
				int_fs_notify_desc.bEndpointAddress;
	}

	if (gadget_is_superspeed(c->cdev->gadget)) {
		DEBUG_MTPB("[%s]\tdual speed line = [%d]\n",
						__func__, __LINE__);
		mtpg_superspeed_in_desc.bEndpointAddress =
				fs_mtpg_in_desc.bEndpointAddress;
		mtpg_superspeed_out_desc.bEndpointAddress =
				fs_mtpg_out_desc.bEndpointAddress;
	}
	pr_info("%s speed %s: IN/%s, OUT/%s\n",
			gadget_is_superspeed(c->cdev->gadget) ? "super" :
			gadget_is_dualspeed(c->cdev->gadget) ? "dual" : "full",
			f->name, mtpg->bulk_in->name, mtpg->bulk_out->name);

	mtpg->reply = mtpg_request_new(cdev->gadget->ep0, USB_PTPREQUEST_GETSTATUS_SIZE);
	if (!mtpg->reply)
		goto out;
	mtpg->reply->complete = mtpg_complete_reply;
	mtpg->reply->context = mtpg;

	if (ptp)
		status = usb_assign_descriptors(f, fs_ptp_descs, hs_ptp_descs,
						ss_ptpg_descs, ss_ptpg_descs);
	else
		status = usb_assign_descriptors(f, fs_mtpg_desc, hs_mtpg_desc,
						ss_mtpg_descs, ss_mtpg_descs);
	if (status)
		goto free_endpoints;

	mtpg->interface_id = id;
	mtpg->bound_function = f;
	mtpg->cdev = cdev;
	status = 0;
	goto unlock;

autoconf_fail:
	status = -ENODEV;
	goto free_endpoints;
out:
	status = -ENOMEM;
free_endpoints:
	mtpg_request_free(mtpg->reply, cdev->gadget->ep0);
	mtpg->reply = NULL;
	mtpg_free_requests(mtpg);
	if (mtpg->bulk_in)
		usb_ep_autoconfig_release(mtpg->bulk_in);
	if (mtpg->bulk_out)
		usb_ep_autoconfig_release(mtpg->bulk_out);
	if (mtpg->int_in)
		usb_ep_autoconfig_release(mtpg->int_in);
	mtpg->bulk_in = NULL;
	mtpg->bulk_out = NULL;
	mtpg->int_in = NULL;
unlock:
	up_write(&mtpg->io_lock);
	return status;
}

static int mtpg_enable_ep(struct usb_function *f, struct usb_ep *ep)
{
	int ret;

	ret = config_ep_by_speed(f->config->cdev->gadget, f, ep);
	if (ret)
		return ret;
	return usb_ep_enable(ep);
}

static void mtpg_function_disable(struct usb_function *f);

static int mtpg_function_set_alt(struct usb_function *f, unsigned intf, unsigned alt)
{
	struct mtpg_dev *dev = mtpg_func_to_dev(f);
	int ret;

	if (alt)
		return -EINVAL;
	if (READ_ONCE(dev->online))
		mtpg_function_disable(f);

	ret = mtpg_enable_ep(f, dev->int_in);
	if (ret)
		return ret;
	ret = mtpg_enable_ep(f, dev->bulk_in);
	if (ret)
		goto disable_intr;
	ret = mtpg_enable_ep(f, dev->bulk_out);
	if (ret)
		goto disable_in;

	dev->cancel_io = 0;
	WRITE_ONCE(dev->error, 0);
	WRITE_ONCE(dev->online, 1);
	mtpg_wake_io(dev);
	return 0;

disable_in:
	usb_ep_disable(dev->bulk_in);
disable_intr:
	usb_ep_disable(dev->int_in);
	return ret;
}

static void mtpg_function_disable(struct usb_function *f)
{
	struct mtpg_dev	*dev = mtpg_func_to_dev(f);

	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	memset(dev->guid, 0, sizeof(dev->guid));
	dev->setup_code = 0;
	spin_unlock_irqrestore(&dev->lock, flags);

	WRITE_ONCE(dev->online, 0);
	WRITE_ONCE(dev->error, 1);

	usb_ep_disable(dev->int_in);
	usb_ep_disable(dev->bulk_in);
	usb_ep_disable(dev->bulk_out);
	mtpg_wake_io(dev);
}


/*PIMA15740-2000 spec: Class specific setup request for MTP*/
static void
mtp_complete_cancel_io(struct usb_ep *ep, struct usb_request *req)
{
	struct mtpg_dev *dev = req->context;
	unsigned long flags;

	DEBUG_MTPB("[%s]\tline = [%d]\n", __func__, __LINE__);
	if (req->status != 0) {
		DEBUG_MTPB("[%s]req->status !=0\tline = [%d]\n",
						 __func__, __LINE__);
		return;
	}

	if (req->actual != USB_PTPREQUEST_CANCELIO_SIZE) {
		DEBUG_MTPB("[%s]USB_PTPREQUEST_CANCELIO_SIZE line = [%d]\n",
							__func__, __LINE__);
		usb_ep_set_halt(ep);

	} else {
		spin_lock_irqsave(&dev->lock, flags);
		memcpy(dev->cancel_io_buf, req->buf, USB_PTPREQUEST_CANCELIO_SIZE);
		spin_unlock_irqrestore(&dev->lock, flags);
		mtp_send_signal(dev, USB_PTPREQUEST_CANCELIO);
	}
}

static void mtp_complete_get_guid(struct usb_ep *ep, struct usb_request *req)
{
	struct mtpg_dev *dev = req->context;
	unsigned int size = min_t(unsigned int, req->actual, MAX_GUID_SIZE);
	unsigned long flags;

	if (req->status)
		return;

	spin_lock_irqsave(&dev->lock, flags);
	memset(dev->guid, 0, sizeof(dev->guid));
	memcpy(dev->guid, req->buf, size);
	spin_unlock_irqrestore(&dev->lock, flags);
}

static bool mtp_ms_descriptor_request(const struct usb_ctrlrequest *ctrl)
{
	u16 index = le16_to_cpu(ctrl->wIndex);

	return ctrl->bRequestType == (USB_DIR_IN | USB_TYPE_VENDOR | USB_RECIP_DEVICE) &&
		(index == 4 || index == 5) &&
		(ctrl->bRequest == 1 || ctrl->bRequest == 0x54 ||
		 ctrl->bRequest == 0x6f || ctrl->bRequest == 0xfe);
}

static bool mtp_ms_string_request(const struct usb_ctrlrequest *ctrl)
{
	return ctrl->bRequestType == (USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE) &&
		ctrl->bRequest == USB_REQ_GET_DESCRIPTOR &&
		le16_to_cpu(ctrl->wValue) == ((USB_DT_STRING << 8) | MTPG_OS_STRING_ID);
}

static bool mtp_guid_request(const struct usb_ctrlrequest *ctrl)
{
	return ctrl->bRequestType == (USB_TYPE_VENDOR | USB_RECIP_DEVICE) &&
		ctrl->bRequest == 0xa3;
}

static int mtp_ctrlrequest(struct mtpg_dev *dev, struct usb_composite_dev *cdev,
			   const struct usb_ctrlrequest *ctrl)
{
	struct usb_request *req = cdev->req;
	u16 index = le16_to_cpu(ctrl->wIndex);
	u16 value = le16_to_cpu(ctrl->wValue);
	u16 length = le16_to_cpu(ctrl->wLength);
	size_t response_length;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&dev->lock, flags);
	dev->setup_code = 0;
	spin_unlock_irqrestore(&dev->lock, flags);

	if (mtp_ms_string_request(ctrl)) {
		response_length = min_t(u16, length, sizeof(mtpg_os_string));
		memcpy(req->buf, mtpg_os_string, response_length);
	} else if (mtp_ms_descriptor_request(ctrl)) {
		size_t interface = offsetof(typeof(mtpg_ext_config_desc),
					    function.bFirstInterfaceNumber);

		response_length = min_t(u16, length, sizeof(mtpg_ext_config_desc));
		memcpy(req->buf, &mtpg_ext_config_desc, response_length);
		if (response_length > interface)
			((u8 *)req->buf)[interface] = dev->interface_id;
	} else if (mtp_guid_request(ctrl)) {
		if (length > USB_COMP_EP0_BUFSIZ)
			return -EOPNOTSUPP;
		response_length = length;
		req->context = dev;
		req->complete = mtp_complete_get_guid;
	} else {
		if (value || index != dev->interface_id)
			return -EOPNOTSUPP;
		if (ctrl->bRequest == USB_PTPREQUEST_CANCELIO) {
			if (ctrl->bRequestType != (USB_TYPE_CLASS | USB_RECIP_INTERFACE) ||
			    length != USB_PTPREQUEST_CANCELIO_SIZE)
				return -EOPNOTSUPP;
			response_length = length;
			req->context = dev;
			req->complete = mtp_complete_cancel_io;
		} else {
			switch (ctrl->bRequest) {
			case USB_PTPREQUEST_RESET:
				if (ctrl->bRequestType != (USB_TYPE_CLASS | USB_RECIP_INTERFACE) ||
				    length)
					return -EOPNOTSUPP;
				break;
			case USB_PTPREQUEST_GETSTATUS:
			case USB_PTPREQUEST_GETEVENT:
				if (ctrl->bRequestType !=
				    (USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE) || !length)
					return -EOPNOTSUPP;
				break;
			default:
				return -EOPNOTSUPP;
			}

			spin_lock_irqsave(&dev->lock, flags);
			dev->setup_code = ctrl->bRequest;
			dev->setup_length = length;
			spin_unlock_irqrestore(&dev->lock, flags);
			ret = mtp_send_signal(dev, ctrl->bRequest);
			if (ret < 0) {
				spin_lock_irqsave(&dev->lock, flags);
				dev->setup_code = 0;
				spin_unlock_irqrestore(&dev->lock, flags);
				return ret;
			}
			return ctrl->bRequest == USB_PTPREQUEST_RESET ?
				USB_GADGET_DELAYED_STATUS : 0;
		}
	}

	req->length = response_length;
	req->zero = response_length < length;
	return usb_ep_queue(cdev->gadget->ep0, req, GFP_ATOMIC);
}

static struct mtpg_dev *mtp_get_device(void)
{
	struct mtpg_dev *dev;
	int ret;

	mutex_lock(&mtpg_lock);
	dev = the_mtpg;
	if (dev) {
		dev->instances++;
		goto unlock;
	}

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev) {
		dev = ERR_PTR(-ENOMEM);
		goto unlock;
	}

	spin_lock_init(&dev->lock);
	init_rwsem(&dev->io_lock);
	mutex_init(&dev->reply_lock);
	kref_init(&dev->ref);
	dev->instances = 1;
	init_waitqueue_head(&dev->intr_wq);
	init_waitqueue_head(&dev->read_wq);
	init_waitqueue_head(&dev->write_wq);
	INIT_LIST_HEAD(&dev->rx_idle);
	INIT_LIST_HEAD(&dev->rx_done);
	INIT_LIST_HEAD(&dev->tx_idle);
	INIT_LIST_HEAD(&dev->intr_idle);
	dev->misc.minor = MISC_DYNAMIC_MINOR;
	dev->misc.name = shortname;
	dev->misc.fops = &mtpg_fops;
	dev->misc.groups = mtpg_groups;
	ret = misc_register(&dev->misc);
	if (ret) {
		kfree(dev);
		dev = ERR_PTR(ret);
		goto unlock;
	}
	the_mtpg = dev;
unlock:
	mutex_unlock(&mtpg_lock);
	return dev;
}

static void mtp_put_device(struct mtpg_dev *dev)
{
	mutex_lock(&mtpg_lock);
	if (!--dev->instances) {
		misc_deregister(&dev->misc);
		the_mtpg = NULL;
		kref_put(&dev->ref, mtpg_free_device);
	}
	mutex_unlock(&mtpg_lock);
}

static struct mtp_instance *to_mtp_instance(struct config_item *item)
{
	return container_of(to_config_group(item), struct mtp_instance,
		func_inst.group);
}

static void mtp_attr_release(struct config_item *item)
{
	struct mtp_instance *fi_mtp = to_mtp_instance(item);

	usb_put_function_instance(&fi_mtp->func_inst);
}

static struct configfs_item_operations mtp_item_ops = {
	.release        = mtp_attr_release,
};

static struct config_item_type mtp_func_type = {
	.ct_item_ops    = &mtp_item_ops,
	.ct_owner       = THIS_MODULE,
};


static int mtp_set_inst_name(struct usb_function_instance *fi, const char *name)
{
	struct mtp_instance *fi_mtp;
	char *ptr;
	int name_len;

	name_len = strlen(name) + 1;
	if (name_len > MAX_INST_NAME_LEN)
		return -ENAMETOOLONG;

	ptr = kstrndup(name, name_len, GFP_KERNEL);
	if (!ptr)
		return -ENOMEM;

	fi_mtp = to_fi_mtp(fi);
	fi_mtp->name = ptr;

	return 0;
}

static void mtp_free_inst(struct usb_function_instance *fi)
{
	struct mtp_instance *fi_mtp;

	fi_mtp = to_fi_mtp(fi);
	kfree(fi_mtp->name);
	mtp_put_device(fi_mtp->dev);
	kfree(fi_mtp->os_desc_group);
	kfree(fi_mtp);
}

struct usb_function_instance *alloc_inst_mtp_ptp(bool mtp_config)
{
	struct mtp_instance *fi_mtp;
	int ret = 0;
	struct usb_os_desc *descs[1];
	char *names[1];

	fi_mtp = kzalloc(sizeof(*fi_mtp), GFP_KERNEL);
	if (!fi_mtp)
		return ERR_PTR(-ENOMEM);
	fi_mtp->func_inst.set_inst_name = mtp_set_inst_name;
	fi_mtp->func_inst.free_func_inst = mtp_free_inst;

	fi_mtp->mtp_os_desc.ext_compat_id = fi_mtp->mtp_ext_compat_id;
	INIT_LIST_HEAD(&fi_mtp->mtp_os_desc.ext_prop);
	descs[0] = &fi_mtp->mtp_os_desc;
	names[0] = "MTP";

	fi_mtp->dev = mtp_get_device();
	if (IS_ERR(fi_mtp->dev)) {
		ret = PTR_ERR(fi_mtp->dev);
		kfree(fi_mtp);
		return ERR_PTR(ret);
	}

	config_group_init_type_name(&fi_mtp->func_inst.group,
					"", &mtp_func_type);
	fi_mtp->os_desc_group = usb_os_desc_prepare_interf_dir(&fi_mtp->func_inst.group, 1,
							    descs, names, THIS_MODULE);
	if (IS_ERR(fi_mtp->os_desc_group)) {
		ret = PTR_ERR(fi_mtp->os_desc_group);
		fi_mtp->os_desc_group = NULL;
		mtp_free_inst(&fi_mtp->func_inst);
		return ERR_PTR(ret);
	}

	return &fi_mtp->func_inst;
}
EXPORT_SYMBOL_GPL(alloc_inst_mtp_ptp);

static struct usb_function_instance *mtp_alloc_inst(void)
{
		return alloc_inst_mtp_ptp(true);
}

static bool mtp_req_match(struct usb_function *f,
			  const struct usb_ctrlrequest *ctrl, bool config0)
{
	return mtp_ms_string_request(ctrl) || mtp_ms_descriptor_request(ctrl) ||
		(!config0 && mtp_guid_request(ctrl));
}

static int mtp_ctrlreq_configfs(struct usb_function *f,
				const struct usb_ctrlrequest *ctrl)
{
	return mtp_ctrlrequest(mtpg_func_to_dev(f), f->config->cdev, ctrl);
}

static void mtp_free(struct usb_function *f)
{
	kfree(f);
}

struct usb_function *function_alloc_mtp_ptp(struct usb_function_instance *fi,
					bool mtp_config)
{
	struct usb_function *function;

	function = kzalloc(sizeof(*function), GFP_KERNEL);
	if (!function)
		return ERR_PTR(-ENOMEM);
	function->name = mtp_config ? mtpg_longname : DRIVER_NAME_PTP;

	function->strings = mtpg_dev_strings;
	function->bind = mtpg_function_bind;
	function->unbind = mtpg_function_unbind;
	function->setup = mtp_ctrlreq_configfs;
	function->req_match = mtp_req_match;
	function->set_alt = mtpg_function_set_alt;
	function->disable = mtpg_function_disable;
	function->free_func = mtp_free;

	return function;
}
EXPORT_SYMBOL_GPL(function_alloc_mtp_ptp);

static struct usb_function *mtp_alloc(struct usb_function_instance *fi)
{
	return function_alloc_mtp_ptp(fi, true);
}

DECLARE_USB_FUNCTION_INIT(mtp, mtp_alloc_inst, mtp_alloc);


MODULE_AUTHOR("Deepak And Madhukar");
MODULE_LICENSE("GPL");
