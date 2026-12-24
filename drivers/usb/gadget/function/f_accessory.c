// SPDX-License-Identifier: GPL-2.0
/*
 * Gadget Function Driver for Android USB accessories
 *
 * Copyright (C) 2011 Google, Inc.
 * Author: Mike Lockwood <lockwood@android.com>
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

/* #define DEBUG */
/* #define VERBOSE_DEBUG */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/poll.h>
#include <linux/delay.h>
#include <linux/wait.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/kthread.h>
#include <linux/atomic.h>
#include <linux/freezer.h>
#include <linux/kref.h>
#include <linux/mutex.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/slab.h>

#include <linux/types.h>
#include <linux/file.h>
#include <linux/device.h>
#include <linux/miscdevice.h>

#include <linux/hid.h>
#include <linux/hiddev.h>
#include <linux/usb.h>
#include <linux/usb/ch9.h>
#include <linux/usb/f_accessory.h>

#include <linux/configfs.h>
#include <linux/usb/composite.h>

#define MAX_INST_NAME_LEN        40
#define BULK_BUFFER_SIZE    16384
#define ACC_STRING_SIZE     256

#define PROTOCOL_VERSION    2

#define ACC_MAX_HID_DESC_SIZE	HID_MAX_DESCRIPTOR_SIZE
#define ACC_MAX_HID_DEVICES	32

/* String IDs */
#define INTERFACE_STRING_INDEX	0

/* number of tx and rx requests to allocate */
#define TX_REQ_MAX 4
#define RX_REQ_MAX 2

struct acc_hid_dev {
	struct list_head	list;
	struct hid_device *hid;
	struct acc_dev *dev;
	/* monotonic non-zero lookup token */
	u64 token;
	/* accessory defined ID */
	int id;
	/* HID report descriptor */
	u8 *report_desc;
	/* length of HID report descriptor */
	int report_desc_len;
	/* number of bytes of report_desc we have received so far */
	int report_desc_offset;
	/* largest parsed HID input report size (in bytes) */
	unsigned int max_in_report_size;
	/* number of in-flight hid_safe_input_report() calls, under dev->lock */
	unsigned int busy;
	/* set while acc_hid_work() registers the device, under dev->lock */
	bool initializing;
	/* set once the device must be unregistered, under dev->lock */
	bool dead;
};

enum acc_ep0_op {
	ACC_EP0_NONE = 0,
	ACC_EP0_GET_PROTOCOL,
	ACC_EP0_STRING,
	ACC_EP0_HID_DESC,
	ACC_EP0_HID_EVENT,
};

struct acc_dev {
	struct usb_function function;
	struct usb_composite_dev *cdev;
	spinlock_t lock;
	/* Serializes bulk ep enable/disable/queue/dequeue; nests outside lock */
	spinlock_t ep_lock;
	struct kref kref;

	struct usb_ep *ep_in;
	struct usb_ep *ep_out;

	/* online indicates state of function_set_alt & function_unbind
	 * set to 1 when we connect
	 */
	int online;

	/* disconnected indicates state of open & release
	 * Set to 1 when we disconnect.
	 * Not cleared until our file is closed.
	 */
	int disconnected;

	/* strings sent by the host */
	char manufacturer[ACC_STRING_SIZE];
	char model[ACC_STRING_SIZE];
	char description[ACC_STRING_SIZE];
	char version[ACC_STRING_SIZE];
	char uri[ACC_STRING_SIZE];
	char serial[ACC_STRING_SIZE];

	/* active ep0 control transfer metadata, protected by lock */
	struct {
		struct usb_request *req;
		enum acc_ep0_op op;
		u64 val;
	} ep0_ctx;

	/*
	 * Monotonic ep0 arming generation and owning cdev/req for locking
	 * ep0 completions, protected by lock. Avoids trusting lockless reads
	 * of shared req->context when other functions overwrite it.
	 */
	u64 ep0_gen;
	struct usb_composite_dev *ep0_cdev;
	struct usb_request *ep0_req;

	/* set to 1 if we have a pending start request */
	int start_requested;

	int audio_mode;

	/* synchronize access to our device file */
	atomic_t open_excl;

	struct list_head tx_idle;

	wait_queue_head_t read_wq;
	wait_queue_head_t write_wq;
	wait_queue_head_t hid_wq;
	struct usb_request *rx_req[RX_REQ_MAX];
	int rx_done;

	/* Bulk request ownership, protected by lock; drained in unbind. */
	bool rx_busy;
	bool rx_in_flight;
	bool rx_discard;
	bool ep_resetting;
	unsigned int tx_pending;

	/* delayed work for handling ACCESSORY_START */
	struct delayed_work start_work;

	/* work for handling ACCESSORY GET PROTOCOL */
	struct work_struct getprotocol_work;

	/* work for handling ACCESSORY SEND STRING */
	struct work_struct sendstring_work;

	/* worker for registering and unregistering hid devices */
	struct work_struct hid_work;

	/* list of active HID devices */
	struct list_head	hid_list;

	/* list of new HID devices to register */
	struct list_head	new_hid_list;

	/* list of dead HID devices to unregister */
	struct list_head	dead_hid_list;

	/* number of acc_hid_dev allocated and not yet freed, under lock */
	unsigned int hid_count;

	/* set by acc_cleanup(); no work may be scheduled afterwards */
	bool cleanup;

	/* set while dev->function is handed out by acc_alloc() */
	bool func_allocated;
};

static struct usb_interface_descriptor acc_interface_desc = {
	.bLength                = USB_DT_INTERFACE_SIZE,
	.bDescriptorType        = USB_DT_INTERFACE,
	.bInterfaceNumber       = 0,
	.bNumEndpoints          = 2,
	.bInterfaceClass        = USB_CLASS_VENDOR_SPEC,
	.bInterfaceSubClass     = USB_SUBCLASS_VENDOR_SPEC,
	.bInterfaceProtocol     = 0,
};

static struct usb_endpoint_descriptor acc_superspeedplus_in_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_IN,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = cpu_to_le16(1024),
};

static struct usb_endpoint_descriptor acc_superspeedplus_out_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_OUT,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = cpu_to_le16(1024),
};

static struct usb_ss_ep_comp_descriptor acc_superspeedplus_comp_desc = {
	.bLength                = sizeof(acc_superspeedplus_comp_desc),
	.bDescriptorType        = USB_DT_SS_ENDPOINT_COMP,

	/* the following 2 values can be tweaked if necessary */
	.bMaxBurst              = 6,
	/* .bmAttributes =      0, */
};

static struct usb_endpoint_descriptor acc_superspeed_in_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_IN,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = cpu_to_le16(1024),
};

static struct usb_endpoint_descriptor acc_superspeed_out_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_OUT,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = cpu_to_le16(1024),
};

static struct usb_ss_ep_comp_descriptor acc_superspeed_comp_desc = {
	.bLength                = sizeof(acc_superspeed_comp_desc),
	.bDescriptorType        = USB_DT_SS_ENDPOINT_COMP,

	/* the following 2 values can be tweaked if necessary */
	.bMaxBurst              = 6,
	/* .bmAttributes =      0, */
};

static struct usb_endpoint_descriptor acc_highspeed_in_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_IN,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = cpu_to_le16(512),
};

static struct usb_endpoint_descriptor acc_highspeed_out_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_OUT,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize         = cpu_to_le16(512),
};

static struct usb_endpoint_descriptor acc_fullspeed_in_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_IN,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
};

static struct usb_endpoint_descriptor acc_fullspeed_out_desc = {
	.bLength                = USB_DT_ENDPOINT_SIZE,
	.bDescriptorType        = USB_DT_ENDPOINT,
	.bEndpointAddress       = USB_DIR_OUT,
	.bmAttributes           = USB_ENDPOINT_XFER_BULK,
};

static struct usb_descriptor_header *fs_acc_descs[] = {
	(struct usb_descriptor_header *) &acc_interface_desc,
	(struct usb_descriptor_header *) &acc_fullspeed_in_desc,
	(struct usb_descriptor_header *) &acc_fullspeed_out_desc,
	NULL,
};

static struct usb_descriptor_header *hs_acc_descs[] = {
	(struct usb_descriptor_header *) &acc_interface_desc,
	(struct usb_descriptor_header *) &acc_highspeed_in_desc,
	(struct usb_descriptor_header *) &acc_highspeed_out_desc,
	NULL,
};

static struct usb_descriptor_header *ss_acc_descs[] = {
	(struct usb_descriptor_header *) &acc_interface_desc,
	(struct usb_descriptor_header *) &acc_superspeed_in_desc,
	(struct usb_descriptor_header *) &acc_superspeed_comp_desc,
	(struct usb_descriptor_header *) &acc_superspeed_out_desc,
	(struct usb_descriptor_header *) &acc_superspeed_comp_desc,
	NULL,
};

static struct usb_descriptor_header *ssp_acc_descs[] = {
	(struct usb_descriptor_header *) &acc_interface_desc,
	(struct usb_descriptor_header *) &acc_superspeedplus_in_desc,
	(struct usb_descriptor_header *) &acc_superspeedplus_comp_desc,
	(struct usb_descriptor_header *) &acc_superspeedplus_out_desc,
	(struct usb_descriptor_header *) &acc_superspeedplus_comp_desc,
	NULL,
};

static struct usb_string acc_string_defs[] = {
	[INTERFACE_STRING_INDEX].s	= "Android Accessory Interface",
	{  },	/* end of list */
};

static struct usb_gadget_strings acc_string_table = {
	.language		= 0x0409,	/* en-US */
	.strings		= acc_string_defs,
};

static struct usb_gadget_strings *acc_strings[] = {
	&acc_string_table,
	NULL,
};

static DEFINE_SPINLOCK(acc_dev_lock);
static DEFINE_MUTEX(acc_setup_lock);
static struct acc_dev *_acc_dev;

struct acc_instance {
	struct usb_function_instance func_inst;
	const char *name;
};

static struct acc_dev *get_acc_dev(void)
{
	struct acc_dev *dev;
	unsigned long flags;

	spin_lock_irqsave(&acc_dev_lock, flags);
	dev = _acc_dev;
	if (dev && !kref_get_unless_zero(&dev->kref))
		dev = NULL;
	spin_unlock_irqrestore(&acc_dev_lock, flags);
	return dev;
}

static void __put_acc_dev(struct kref *kref)
{
	struct acc_dev *dev = container_of(kref, struct acc_dev, kref);

	/* Must not sleep: completion handlers can drop the final reference. */
	kfree(dev);
}

static void put_acc_dev(struct acc_dev *dev)
{
	kref_put(&dev->kref, __put_acc_dev);
}

static inline struct acc_dev *func_to_dev(struct usb_function *f)
{
	return container_of(f, struct acc_dev, function);
}

/* The caller must hold dev->lock. */
static void acc_schedule_hid_work(struct acc_dev *dev)
{
	if (!dev->cleanup)
		schedule_work(&dev->hid_work);
}

/* The caller must hold dev->lock. */
static bool acc_hid_any_dead_busy(struct acc_dev *dev)
{
	struct acc_hid_dev *hid;

	list_for_each_entry(hid, &dev->hid_list, list) {
		if (hid->dead && hid->busy)
			return true;
	}
	return false;
}

/* The caller must hold dev->lock. */
static void acc_hid_kill(struct acc_dev *dev, struct acc_hid_dev *hid)
{
	/* Initializing or busy devices move to dead_hid_list once released. */
	hid->dead = true;
	if (!hid->initializing && !hid->busy)
		list_move(&hid->list, &dev->dead_hid_list);
}

static struct usb_request *acc_request_new(struct usb_ep *ep, int buffer_size)
{
	struct usb_request *req = usb_ep_alloc_request(ep, GFP_KERNEL);

	if (!req)
		return NULL;

	/* now allocate buffers for the requests */
	req->buf = kmalloc(buffer_size, GFP_KERNEL);
	if (!req->buf) {
		usb_ep_free_request(ep, req);
		return NULL;
	}

	return req;
}

static void acc_request_free(struct usb_request *req, struct usb_ep *ep)
{
	if (req) {
		kfree(req->buf);
		usb_ep_free_request(ep, req);
	}
}

/* add a request to the tail of a list */
static void req_put(struct acc_dev *dev, struct list_head *head,
		struct usb_request *req)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	list_add_tail(&req->list, head);
	spin_unlock_irqrestore(&dev->lock, flags);
}

/* remove a request from the head of a list */
static struct usb_request *req_get(struct acc_dev *dev, struct list_head *head)
{
	unsigned long flags;
	struct usb_request *req;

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

static void acc_set_disconnected(struct acc_dev *dev)
{
	dev->disconnected = 1;
}

static void acc_complete_in(struct usb_ep *ep, struct usb_request *req)
{
	/* the requests are freed before the function, which pins the dev */
	struct acc_dev *dev = req->context;
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	if (req->status == -ESHUTDOWN && !dev->ep_resetting) {
		pr_debug("acc_complete_in set disconnected");
		acc_set_disconnected(dev);
		dev->rx_done = 0;
		if (dev->rx_in_flight)
			dev->rx_discard = true;
		wake_up(&dev->read_wq);
	}
	list_add_tail(&req->list, &dev->tx_idle);
	dev->tx_pending--;
	/* Wake under dev->lock so unbind cannot free dev first. */
	wake_up(&dev->write_wq);
	spin_unlock_irqrestore(&dev->lock, flags);
}

static void acc_complete_out(struct usb_ep *ep, struct usb_request *req)
{
	/* the requests are freed before the function, which pins the dev */
	struct acc_dev *dev = req->context;
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	if (req->status == -ESHUTDOWN && !dev->ep_resetting) {
		pr_debug("acc_complete_out set disconnected");
		acc_set_disconnected(dev);
		wake_up(&dev->write_wq);
	}
	dev->rx_done = (req->status == 0 && dev->online && !dev->disconnected &&
			!dev->cleanup && !dev->rx_discard);
	dev->rx_discard = false;
	dev->rx_in_flight = false;
	/* Wake under dev->lock so unbind cannot free dev first. */
	wake_up(&dev->read_wq);
	spin_unlock_irqrestore(&dev->lock, flags);
}

static void acc_complete_setup_noop(struct usb_ep *ep, struct usb_request *req);

/*
 * Disarm shared cdev->req so stale accessory handlers never re-fire.
 * The caller must hold cdev->lock when cdev is non-NULL.
 */
static void acc_ep0_disarm_locked(struct usb_composite_dev *cdev,
				  struct usb_request *req)
{
	req->length = 0;
	WRITE_ONCE(req->context, NULL);
	/* Pairs with smp_load_acquire(&req->complete) in ep0 completions. */
	smp_store_release(&req->complete, acc_complete_setup_noop);
	if (cdev && cdev->req == req)
		cdev->setup_pending = false;
}

/* Look up the cdev that armed req without reading req->context locklessly. */
static struct usb_composite_dev *acc_ep0_lookup_cdev(struct acc_dev *dev,
						     struct usb_request *req)
{
	struct usb_composite_dev *cdev;
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	cdev = (dev->ep0_req == req) ? dev->ep0_cdev : NULL;
	spin_unlock_irqrestore(&dev->lock, flags);
	return cdev;
}

/* The caller must hold dev->lock. */
static bool acc_ep0_take_ctx(struct acc_dev *dev, struct usb_request *req,
			     enum acc_ep0_op op, u64 *val)
{
	if (dev->ep0_ctx.req != req || dev->ep0_ctx.op != op)
		return false;
	if (val)
		*val = dev->ep0_ctx.val;
	dev->ep0_ctx.req = NULL;
	dev->ep0_ctx.op = ACC_EP0_NONE;
	return true;
}

static atomic64_t acc_next_hid_token;

static u64 acc_alloc_hid_token(void)
{
	u64 token;

	do {
		token = (u64)atomic64_inc_return(&acc_next_hid_token);
	} while (!token);

	return token;
}

/* The caller must hold dev->lock. */
static struct acc_hid_dev *acc_hid_from_token(struct list_head *list,
					      u64 token)
{
	struct acc_hid_dev *hid;

	if (!token)
		return NULL;

	list_for_each_entry(hid, list, list) {
		if (hid->token == token)
			return hid;
	}
	return NULL;
}

static char *acc_string_dest(struct acc_dev *dev, u64 index)
{
	switch (index) {
	case ACCESSORY_STRING_MANUFACTURER:
		return dev->manufacturer;
	case ACCESSORY_STRING_MODEL:
		return dev->model;
	case ACCESSORY_STRING_DESCRIPTION:
		return dev->description;
	case ACCESSORY_STRING_VERSION:
		return dev->version;
	case ACCESSORY_STRING_URI:
		return dev->uri;
	case ACCESSORY_STRING_SERIAL:
		return dev->serial;
	default:
		return NULL;
	}
}

static void acc_complete_set_string(struct usb_ep *ep, struct usb_request *req)
{
	struct usb_composite_dev *cdev;
	int status = 0;
	unsigned int req_len, length;
	u64 string_index = 0;
	struct acc_dev *dev;
	char *string_dest = NULL;
	bool bad_index = false;
	bool disarm = true;
	unsigned long cdev_flags;

	/* Pairs with smp_store_release(&req->complete, ...) on arm/disarm. */
	if (smp_load_acquire(&req->complete) != acc_complete_set_string)
		return;

	dev = get_acc_dev();
	if (!dev)
		return;

	cdev = acc_ep0_lookup_cdev(dev, req);
	if (!cdev) {
		put_acc_dev(dev);
		return;
	}

	spin_lock_irqsave(&cdev->lock, cdev_flags);
	if (cdev->req != req || req->complete != acc_complete_set_string ||
	    req->context != cdev || req->status == -EINPROGRESS) {
		spin_unlock_irqrestore(&cdev->lock, cdev_flags);
		put_acc_dev(dev);
		return;
	}
	status = req->status;
	req_len = req->length;
	length = req->actual;
	spin_lock(&dev->lock);
	if (acc_ep0_take_ctx(dev, req, ACC_EP0_STRING, &string_index) &&
	    status == 0 && length && length <= req_len &&
	    length <= USB_COMP_EP0_BUFSIZ) {
		string_dest = acc_string_dest(dev, string_index);
		if (string_dest) {
			if (length >= ACC_STRING_SIZE)
				length = ACC_STRING_SIZE - 1;

			memcpy(string_dest, req->buf, length);
			/* ensure zero termination */
			string_dest[length] = 0;
			if (!dev->cleanup)
				schedule_work(&dev->sendstring_work);
		} else {
			bad_index = true;
		}
	}
	if (dev->ep0_ctx.req == req) {
		disarm = false;
	} else if (dev->ep0_req == req && dev->ep0_cdev == cdev) {
		dev->ep0_cdev = NULL;
		dev->ep0_req = NULL;
	}
	spin_unlock(&dev->lock);
	if (disarm)
		acc_ep0_disarm_locked(cdev, req);
	spin_unlock_irqrestore(&cdev->lock, cdev_flags);

	if (status != 0)
		pr_err_ratelimited("%s, err %d\n", __func__, status);
	if (bad_index)
		pr_err_ratelimited("unknown accessory string index %llu\n",
				   string_index);
	put_acc_dev(dev);
}

static void acc_complete_set_hid_report_desc(struct usb_ep *ep,
		struct usb_request *req)
{
	struct usb_composite_dev *cdev;
	int status = 0;
	unsigned int req_len, length;
	u64 token;
	struct acc_hid_dev *hid;
	struct acc_dev *dev;
	bool disarm = true;
	unsigned long cdev_flags;

	/* Pairs with smp_store_release(&req->complete, ...) on arm/disarm. */
	if (smp_load_acquire(&req->complete) != acc_complete_set_hid_report_desc)
		return;

	dev = get_acc_dev();
	if (!dev)
		return;

	cdev = acc_ep0_lookup_cdev(dev, req);
	if (!cdev) {
		put_acc_dev(dev);
		return;
	}

	spin_lock_irqsave(&cdev->lock, cdev_flags);
	if (cdev->req != req ||
	    req->complete != acc_complete_set_hid_report_desc ||
	    req->context != cdev || req->status == -EINPROGRESS) {
		spin_unlock_irqrestore(&cdev->lock, cdev_flags);
		put_acc_dev(dev);
		return;
	}
	status = req->status;
	req_len = req->length;
	length = req->actual;
	spin_lock(&dev->lock);
	if (acc_ep0_take_ctx(dev, req, ACC_EP0_HID_DESC, &token) &&
	    status == 0 && length && length <= req_len &&
	    length <= USB_COMP_EP0_BUFSIZ) {
		hid = acc_hid_from_token(&dev->new_hid_list, token);
		if (hid && !hid->dead && !hid->initializing &&
		    hid->report_desc_offset >= 0 &&
		    hid->report_desc_offset <= hid->report_desc_len &&
		    length <= hid->report_desc_len - hid->report_desc_offset) {
			memcpy(hid->report_desc + hid->report_desc_offset,
			       req->buf, length);
			hid->report_desc_offset += length;
			if (hid->report_desc_offset == hid->report_desc_len)
				acc_schedule_hid_work(dev);
		}
	}
	if (dev->ep0_ctx.req == req) {
		disarm = false;
	} else if (dev->ep0_req == req && dev->ep0_cdev == cdev) {
		dev->ep0_cdev = NULL;
		dev->ep0_req = NULL;
	}
	spin_unlock(&dev->lock);
	if (disarm)
		acc_ep0_disarm_locked(cdev, req);
	spin_unlock_irqrestore(&cdev->lock, cdev_flags);

	if (status != 0)
		pr_err_ratelimited("%s, err %d\n", __func__, status);
	put_acc_dev(dev);
}

static void acc_complete_send_hid_event(struct usb_ep *ep,
		struct usb_request *req)
{
	struct usb_composite_dev *cdev;
	int status = 0;
	unsigned int req_len, length = 0;
	u64 token;
	struct acc_hid_dev *hid = NULL;
	struct hid_device *hdev = NULL;
	struct acc_dev *dev;
	u8 *report_buf = NULL;
	unsigned int buf_len = 0;
	bool disarm = true;
	unsigned long cdev_flags;

	/* Pairs with smp_store_release(&req->complete, ...) on arm/disarm. */
	if (smp_load_acquire(&req->complete) != acc_complete_send_hid_event)
		return;

	dev = get_acc_dev();
	if (!dev)
		return;

	cdev = acc_ep0_lookup_cdev(dev, req);
	if (!cdev) {
		put_acc_dev(dev);
		return;
	}

	/* Copy payload and pin hdev before disarming cdev->req and entering HID. */
	spin_lock_irqsave(&cdev->lock, cdev_flags);
	if (cdev->req != req || req->complete != acc_complete_send_hid_event ||
	    req->context != cdev || req->status == -EINPROGRESS) {
		spin_unlock_irqrestore(&cdev->lock, cdev_flags);
		put_acc_dev(dev);
		return;
	}
	status = req->status;
	req_len = req->length;
	length = req->actual;
	spin_lock(&dev->lock);
	if (acc_ep0_take_ctx(dev, req, ACC_EP0_HID_EVENT, &token) &&
	    !dev->cleanup && status == 0 && length && length <= req_len &&
	    length <= USB_COMP_EP0_BUFSIZ) {
		hid = acc_hid_from_token(&dev->hid_list, token);
		if (hid && !hid->dead && hid->hid) {
			buf_len = max_t(unsigned int, length,
					hid->max_in_report_size);
			/* +7 tail pad for legacy 8-byte HID extract */
			report_buf = kzalloc(buf_len + 7, GFP_ATOMIC);
			if (report_buf) {
				memcpy(report_buf, req->buf, length);
				hdev = hid->hid;
				hid->busy++;
			}
		}
	}
	if (dev->ep0_ctx.req == req) {
		disarm = false;
	} else if (dev->ep0_req == req && dev->ep0_cdev == cdev) {
		dev->ep0_cdev = NULL;
		dev->ep0_req = NULL;
	}
	spin_unlock(&dev->lock);
	if (disarm)
		acc_ep0_disarm_locked(cdev, req);
	spin_unlock_irqrestore(&cdev->lock, cdev_flags);

	if (status != 0)
		pr_err_ratelimited("%s, err %d\n", __func__, status);
	if (hdev) {
		unsigned long dev_flags;

		hid_safe_input_report(hdev, HID_INPUT_REPORT, report_buf,
				      buf_len, length, 1);
		kfree(report_buf);

		spin_lock_irqsave(&dev->lock, dev_flags);
		hid->busy--;
		if (!hid->busy && hid->dead) {
			list_move(&hid->list, &dev->dead_hid_list);
			acc_schedule_hid_work(dev);
			wake_up_all(&dev->hid_wq);
		}
		spin_unlock_irqrestore(&dev->lock, dev_flags);
	}

	put_acc_dev(dev);
}

/* Caller must hold hid->driver_input_lock. */
static int acc_hid_check_reports(struct hid_device *hid,
				 unsigned int *max_in_report_size)
{
	struct hid_report *report;
	struct hid_report_enum *report_enum;
	unsigned int max_in = 0;
	int i;

	for (i = 0; i < HID_REPORT_TYPES; i++) {
		report_enum = &hid->report_enum[i];
		list_for_each_entry(report, &report_enum->report_list, list) {
			unsigned int expected_size = DIV_ROUND_UP(report->size, 8);

			/*
			 * hid_report_len() is not used here because it relies on
			 * report->id > 0 to determine if an extra byte is needed.
			 * However, hid_report_raw_event() uses report_enum->numbered.
			 * If a descriptor has some reports with IDs and some without,
			 * hid_report_len() will underestimate the size of the ID-less
			 * report by 1 byte, leading to a 1-byte OOB write.
			 */
			if (report_enum->numbered)
				expected_size++;

			if (expected_size > USB_COMP_EP0_BUFSIZ) {
				pr_err_ratelimited("AOA hid report size %u is too large\n",
						   expected_size);
				return -EINVAL;
			}
			if (i == HID_INPUT_REPORT && expected_size > max_in)
				max_in = expected_size;
		}
	}

	if (max_in_report_size)
		*max_in_report_size = max_in;
	return 0;
}

static int acc_hid_parse(struct hid_device *hid)
{
	struct acc_hid_dev *hdev = hid->driver_data;

	return hid_parse_report(hid, hdev->report_desc, hdev->report_desc_len);
}

static int acc_hid_start(struct hid_device *hid)
{
	struct acc_hid_dev *hdev = hid->driver_data;
	unsigned int max_in = 0;
	unsigned long flags;
	int ret;

	/*
	 * 5.10 lacks hid->initial_quirks and hid_device_probe() resets
	 * hid->quirks before calling probe(), so set NO_INIT_REPORTS here
	 * before hid_hw_start() calls hid_connect().
	 */
	hid->quirks |= HID_QUIRK_NO_INIT_REPORTS;

	/*
	 * Reject oversized reports before hid_connect() exposes input or
	 * hidraw nodes. hid_device_probe() holds hid->driver_input_lock.
	 */
	ret = acc_hid_check_reports(hid, &max_in);
	if (ret)
		return ret;

	if (hdev && hdev->dev) {
		spin_lock_irqsave(&hdev->dev->lock, flags);
		hdev->max_in_report_size = max_in;
		spin_unlock_irqrestore(&hdev->dev->lock, flags);
	}
	return 0;
}

static void acc_hid_stop(struct hid_device *hid)
{
}

static int acc_hid_open(struct hid_device *hid)
{
	return 0;
}

static void acc_hid_close(struct hid_device *hid)
{
}

static int acc_hid_raw_request(struct hid_device *hid, unsigned char reportnum,
	__u8 *buf, size_t len, unsigned char rtype, int reqtype)
{
	return -EOPNOTSUPP;
}

static struct hid_ll_driver acc_hid_ll_driver = {
	.parse = acc_hid_parse,
	.start = acc_hid_start,
	.stop = acc_hid_stop,
	.open = acc_hid_open,
	.close = acc_hid_close,
	.raw_request = acc_hid_raw_request,
};

static struct acc_hid_dev *acc_hid_new(struct acc_dev *dev,
		int id, int desc_len)
{
	struct acc_hid_dev *hdev;

	hdev = kzalloc(sizeof(*hdev), GFP_ATOMIC);
	if (!hdev)
		return NULL;
	hdev->report_desc = kzalloc(desc_len, GFP_ATOMIC);
	if (!hdev->report_desc) {
		kfree(hdev);
		return NULL;
	}
	hdev->dev = dev;
	hdev->token = acc_alloc_hid_token();
	hdev->id = id;
	hdev->report_desc_len = desc_len;

	return hdev;
}

static struct acc_hid_dev *acc_hid_get(struct list_head *list, int id)
{
	struct acc_hid_dev *hid;

	list_for_each_entry(hid, list, list) {
		if (hid->id == id && !hid->dead)
			return hid;
	}
	return NULL;
}

/* The caller must hold dev->lock. */
static int acc_register_hid_locked(struct acc_dev *dev, int id, int desc_length)
{
	struct acc_hid_dev *hid, *new_hid;

	/* report descriptor length must be > 0 and within HID limits */
	if (desc_length <= 0 || desc_length > ACC_MAX_HID_DESC_SIZE)
		return -EINVAL;

	if (dev->hid_count >= ACC_MAX_HID_DEVICES)
		return -EBUSY;

	new_hid = acc_hid_new(dev, id, desc_length);
	if (!new_hid)
		return -ENOMEM;
	/* replace HID if one already exists with this ID */
	hid = acc_hid_get(&dev->hid_list, id);
	if (!hid)
		hid = acc_hid_get(&dev->new_hid_list, id);
	if (hid)
		acc_hid_kill(dev, hid);

	dev->hid_count++;
	list_add(&new_hid->list, &dev->new_hid_list);
	if (hid)
		acc_schedule_hid_work(dev);

	return 0;
}

/* The caller must hold dev->lock. */
static int acc_unregister_hid_locked(struct acc_dev *dev, int id)
{
	struct acc_hid_dev *hid;

	hid = acc_hid_get(&dev->hid_list, id);
	if (!hid)
		hid = acc_hid_get(&dev->new_hid_list, id);
	if (!hid)
		return -EINVAL;

	acc_hid_kill(dev, hid);
	acc_schedule_hid_work(dev);
	return 0;
}

static int create_bulk_endpoints(struct acc_dev *dev,
				struct usb_endpoint_descriptor *in_desc,
				struct usb_endpoint_descriptor *out_desc)
{
	struct usb_composite_dev *cdev = dev->cdev;
	struct usb_request *req;
	struct usb_ep *ep;
	int i;

	DBG(cdev, "create_bulk_endpoints dev: %p\n", dev);

	ep = usb_ep_autoconfig(cdev->gadget, in_desc);
	if (!ep) {
		DBG(cdev, "usb_ep_autoconfig for ep_in failed\n");
		return -ENODEV;
	}
	DBG(cdev, "usb_ep_autoconfig for ep_in got %s\n", ep->name);
	ep->driver_data = dev;		/* claim the endpoint */
	dev->ep_in = ep;

	ep = usb_ep_autoconfig(cdev->gadget, out_desc);
	if (!ep) {
		DBG(cdev, "usb_ep_autoconfig for ep_out failed\n");
		usb_ep_autoconfig_release(dev->ep_in);
		dev->ep_in = NULL;
		return -ENODEV;
	}
	DBG(cdev, "usb_ep_autoconfig for ep_out got %s\n", ep->name);
	ep->driver_data = dev;		/* claim the endpoint */
	dev->ep_out = ep;

	/* now allocate requests for our endpoints */
	for (i = 0; i < TX_REQ_MAX; i++) {
		req = acc_request_new(dev->ep_in, BULK_BUFFER_SIZE);
		if (!req)
			goto fail;
		req->complete = acc_complete_in;
		req->context = dev;
		req_put(dev, &dev->tx_idle, req);
	}
	for (i = 0; i < RX_REQ_MAX; i++) {
		req = acc_request_new(dev->ep_out, BULK_BUFFER_SIZE);
		if (!req)
			goto fail;
		req->complete = acc_complete_out;
		req->context = dev;
		dev->rx_req[i] = req;
	}

	return 0;

fail:
	pr_err("acc_bind() could not allocate requests\n");
	while ((req = req_get(dev, &dev->tx_idle)))
		acc_request_free(req, dev->ep_in);
	for (i = 0; i < RX_REQ_MAX; i++) {
		acc_request_free(dev->rx_req[i], dev->ep_out);
		dev->rx_req[i] = NULL;
	}
	usb_ep_autoconfig_release(dev->ep_in);
	usb_ep_autoconfig_release(dev->ep_out);
	dev->ep_in = NULL;
	dev->ep_out = NULL;

	return -ENOMEM;
}

static ssize_t acc_read(struct file *fp, char __user *buf,
	size_t count, loff_t *pos)
{
	struct acc_dev *dev = fp->private_data;
	struct usb_request *req;
	void *kbuf;
	ssize_t r = 0;
	size_t data_length;
	unsigned int xfer = 0, maxp;
	int ret = 0;

	pr_debug("acc_read(%zu)\n", count);

	spin_lock_irq(&dev->lock);
	if (dev->disconnected || dev->cleanup) {
		spin_unlock_irq(&dev->lock);
		pr_debug("acc_read disconnected");
		return -ENODEV;
	}
	spin_unlock_irq(&dev->lock);

	if (!count)
		return 0;

	if (count > BULK_BUFFER_SIZE)
		count = BULK_BUFFER_SIZE;

	kbuf = kvmalloc(count, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	/* Block until online and no other reader or UDC owns rx_req[0]. */
	pr_debug("acc_read: waiting for online\n");
	spin_lock_irq(&dev->lock);
	ret = wait_event_interruptible_lock_irq(dev->read_wq,
						(dev->online && !dev->rx_busy &&
						 !dev->rx_in_flight) ||
						dev->disconnected ||
						dev->cleanup, dev->lock);
	if (ret < 0) {
		spin_unlock_irq(&dev->lock);
		kvfree(kbuf);
		return ret;
	}
	if (dev->disconnected || dev->cleanup) {
		spin_unlock_irq(&dev->lock);
		kvfree(kbuf);
		return -ENODEV;
	}
	dev->rx_busy = true;
	req = dev->rx_req[0];
	if (!req) {
		spin_unlock_irq(&dev->lock);
		pr_warn("acc_read: USB request already handled/freed");
		r = -EINVAL;
		goto done;
	}
	if (dev->rx_done) {
		dev->rx_done = 0;
		spin_unlock_irq(&dev->lock);
		goto copy_data;
	}
	spin_unlock_irq(&dev->lock);

requeue_req:
	/* queue a request */
	spin_lock_irq(&dev->ep_lock);
	spin_lock(&dev->lock);
	if (!dev->online || dev->disconnected || dev->cleanup) {
		spin_unlock(&dev->lock);
		spin_unlock_irq(&dev->ep_lock);
		r = -EIO;
		goto done;
	}
	maxp = dev->ep_out ? dev->ep_out->maxpacket : 0;
	if (!maxp) {
		spin_unlock(&dev->lock);
		spin_unlock_irq(&dev->ep_lock);
		r = -EIO;
		goto done;
	}
	data_length = roundup(count, maxp);
	if (data_length > BULK_BUFFER_SIZE)
		data_length = rounddown(BULK_BUFFER_SIZE, maxp);
	if (!data_length) {
		spin_unlock(&dev->lock);
		spin_unlock_irq(&dev->ep_lock);
		r = -EINVAL;
		goto done;
	}
	req->length = data_length;
	req->actual = 0;
	req->status = 0;
	dev->rx_done = 0;
	dev->rx_discard = false;
	dev->rx_in_flight = true;
	spin_unlock(&dev->lock);

	ret = usb_ep_queue(dev->ep_out, req, GFP_ATOMIC);
	if (ret < 0) {
		spin_lock(&dev->lock);
		dev->rx_in_flight = false;
		spin_unlock(&dev->lock);
		spin_unlock_irq(&dev->ep_lock);
		r = -EIO;
		goto done;
	}
	spin_unlock_irq(&dev->ep_lock);
	pr_debug("rx %p queue\n", req);

	/* wait for a request to complete */
	spin_lock_irq(&dev->lock);
	ret = wait_event_interruptible_lock_irq(dev->read_wq,
						!dev->rx_in_flight ||
						!dev->online ||
						dev->disconnected ||
						dev->cleanup,
						dev->lock);
	if (dev->rx_in_flight) {
		/*
		 * Cancel asynchronously without blocking uninterruptibly;
		 * rx_in_flight prevents reuse or free until UDC gives it back.
		 * Discard any late completion if the link or instance is gone.
		 */
		if (!dev->online || dev->disconnected || dev->cleanup)
			dev->rx_discard = true;
		spin_unlock_irq(&dev->lock);
		spin_lock_irq(&dev->ep_lock);
		spin_lock(&dev->lock);
		if (dev->rx_in_flight && dev->ep_out && dev->ep_out->enabled) {
			spin_unlock(&dev->lock);
			usb_ep_dequeue(dev->ep_out, req);
		} else {
			spin_unlock(&dev->lock);
		}
		spin_unlock_irq(&dev->ep_lock);
		r = ret < 0 ? ret : -EIO;
		goto done;
	}
	if (!dev->online || dev->disconnected || dev->cleanup || !dev->rx_done) {
		dev->rx_done = 0;
		spin_unlock_irq(&dev->lock);
		r = -EIO;
		goto done;
	}
	dev->rx_done = 0;
	spin_unlock_irq(&dev->lock);

copy_data:
	if (req->status != 0) {
		r = -EIO;
		goto done;
	}
	/* If we got a 0-len packet, throw it back and try again. */
	if (req->actual == 0) {
		if (signal_pending(current)) {
			r = -ERESTARTSYS;
			goto done;
		}
		cond_resched();
		goto requeue_req;
	}

	pr_debug("rx %p %u\n", req, req->actual);
	xfer = (req->actual < count) ? req->actual : count;
	memcpy(kbuf, req->buf, xfer);
	r = xfer;

done:
	spin_lock_irq(&dev->lock);
	dev->rx_busy = false;
	wake_up(&dev->read_wq);
	spin_unlock_irq(&dev->lock);

	if (r > 0 && copy_to_user(buf, kbuf, xfer))
		r = -EFAULT;
	kvfree(kbuf);

	pr_debug("acc_read returning %zd\n", r);
	return r;
}

static ssize_t acc_write(struct file *fp, const char __user *buf,
	size_t count, loff_t *pos)
{
	struct acc_dev *dev = fp->private_data;
	struct usb_request *req;
	void *kbuf;
	ssize_t written = 0;
	unsigned int xfer, maxp;
	int err = 0;
	int ret;

	pr_debug("acc_write(%zu)\n", count);

	spin_lock_irq(&dev->lock);
	if (!dev->online || dev->disconnected || dev->cleanup) {
		spin_unlock_irq(&dev->lock);
		pr_debug("acc_write disconnected or not online");
		return -ENODEV;
	}
	spin_unlock_irq(&dev->lock);

	if (!count)
		return 0;

	kbuf = kvmalloc(min_t(size_t, count, BULK_BUFFER_SIZE), GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	while (count > 0) {
		if (signal_pending(current)) {
			err = -ERESTARTSYS;
			break;
		}
		cond_resched();

		xfer = min_t(size_t, count, BULK_BUFFER_SIZE);
		if (copy_from_user(kbuf, buf, xfer)) {
			err = -EFAULT;
			break;
		}

		spin_lock_irq(&dev->lock);
		ret = wait_event_interruptible_lock_irq(dev->write_wq,
							!list_empty(&dev->tx_idle) ||
							!dev->online ||
							dev->disconnected ||
							dev->cleanup,
							dev->lock);
		if (ret < 0) {
			spin_unlock_irq(&dev->lock);
			err = ret;
			break;
		}
		if (!dev->online || dev->disconnected || dev->cleanup) {
			spin_unlock_irq(&dev->lock);
			pr_debug("%s: dev->error\n", __func__);
			err = -EIO;
			break;
		}
		req = list_first_entry(&dev->tx_idle, struct usb_request, list);
		list_del(&req->list);
		dev->tx_pending++;
		spin_unlock_irq(&dev->lock);

		memcpy(req->buf, kbuf, xfer);
		req->length = xfer;

		spin_lock_irq(&dev->ep_lock);
		spin_lock(&dev->lock);
		maxp = dev->ep_in ? dev->ep_in->maxpacket : 0;
		if (!dev->online || dev->disconnected || dev->cleanup ||
		    !maxp) {
			list_add_tail(&req->list, &dev->tx_idle);
			dev->tx_pending--;
			wake_up(&dev->write_wq);
			spin_unlock(&dev->lock);
			spin_unlock_irq(&dev->ep_lock);
			err = -EIO;
			break;
		}
		/* Send ZLP only on the final chunk if maxpacket-aligned. */
		req->zero = (xfer == count) && ((xfer % maxp) == 0);
		spin_unlock(&dev->lock);

		ret = usb_ep_queue(dev->ep_in, req, GFP_ATOMIC);
		if (ret < 0) {
			spin_lock(&dev->lock);
			list_add_tail(&req->list, &dev->tx_idle);
			dev->tx_pending--;
			wake_up(&dev->write_wq);
			spin_unlock(&dev->lock);
			spin_unlock_irq(&dev->ep_lock);
			pr_debug("acc_write: xfer error %d\n", ret);
			err = -EIO;
			break;
		}
		spin_unlock_irq(&dev->ep_lock);

		buf += xfer;
		count -= xfer;
		written += xfer;
	}

	kvfree(kbuf);
	pr_debug("%s returning %zd\n", __func__,
		 written ? written : (ssize_t)err);
	return written ? written : err;
}

static long acc_ioctl(struct file *fp, unsigned code, unsigned long value)
{
	struct acc_dev *dev = fp->private_data;
	char str[ACC_STRING_SIZE];
	char *src = NULL;
	int ret;

	switch (code) {
	case ACCESSORY_GET_STRING_MANUFACTURER:
		src = dev->manufacturer;
		break;
	case ACCESSORY_GET_STRING_MODEL:
		src = dev->model;
		break;
	case ACCESSORY_GET_STRING_DESCRIPTION:
		src = dev->description;
		break;
	case ACCESSORY_GET_STRING_VERSION:
		src = dev->version;
		break;
	case ACCESSORY_GET_STRING_URI:
		src = dev->uri;
		break;
	case ACCESSORY_GET_STRING_SERIAL:
		src = dev->serial;
		break;
	case ACCESSORY_IS_START_REQUESTED:
		spin_lock_irq(&dev->lock);
		ret = dev->cleanup ? -ENODEV : dev->start_requested;
		spin_unlock_irq(&dev->lock);
		return ret;
	case ACCESSORY_GET_AUDIO_MODE:
		spin_lock_irq(&dev->lock);
		ret = dev->cleanup ? -ENODEV : dev->audio_mode;
		spin_unlock_irq(&dev->lock);
		return ret;
	}
	if (!src)
		return -EINVAL;

	/* the strings are rewritten from ep0 completion context */
	spin_lock_irq(&dev->lock);
	if (dev->cleanup) {
		spin_unlock_irq(&dev->lock);
		return -ENODEV;
	}
	strscpy(str, src, sizeof(str));
	spin_unlock_irq(&dev->lock);

	ret = strlen(str) + 1;
	if (copy_to_user((void __user *)value, str, ret))
		ret = -EFAULT;
	return ret;
}

static int acc_open(struct inode *ip, struct file *fp)
{
	struct acc_dev *dev = get_acc_dev();
	unsigned long flags;

	if (!dev)
		return -ENODEV;

	if (atomic_xchg(&dev->open_excl, 1)) {
		put_acc_dev(dev);
		return -EBUSY;
	}

	spin_lock_irqsave(&dev->lock, flags);
	if (dev->cleanup) {
		spin_unlock_irqrestore(&dev->lock, flags);
		WARN_ON(!atomic_xchg(&dev->open_excl, 0));
		put_acc_dev(dev);
		return -ENODEV;
	}
	dev->disconnected = 0;
	spin_unlock_irqrestore(&dev->lock, flags);

	fp->private_data = dev;
	return 0;
}

static int acc_release(struct inode *ip, struct file *fp)
{
	struct acc_dev *dev = fp->private_data;
	unsigned long flags;

	if (!dev)
		return -ENOENT;

	/* indicate that we are disconnected
	 * still could be online so don't touch online flag
	 */
	spin_lock_irqsave(&dev->lock, flags);
	dev->disconnected = 1;
	dev->rx_done = 0;
	if (dev->rx_in_flight)
		dev->rx_discard = true;
	spin_unlock_irqrestore(&dev->lock, flags);

	fp->private_data = NULL;
	WARN_ON(!atomic_xchg(&dev->open_excl, 0));
	put_acc_dev(dev);
	return 0;
}

/* file operations for /dev/usb_accessory */
static const struct file_operations acc_fops = {
	.owner = THIS_MODULE,
	.read = acc_read,
	.write = acc_write,
	.unlocked_ioctl = acc_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.open = acc_open,
	.release = acc_release,
};

static struct miscdevice acc_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "usb_accessory",
	.fops = &acc_fops,
};

/*
 * True no-op completion for 0-length status stages and disarmed requests:
 * must not acquire cdev->lock (usb_composite_setup_continue()/cdns3) and
 * must not locklessly dereference req->context (other gadget functions can
 * overwrite shared cdev->req->context with non-cdev pointers without barriers).
 */
static void acc_complete_setup_noop(struct usb_ep *ep, struct usb_request *req)
{
}

static void acc_complete_get_protocol(struct usb_ep *ep,
				      struct usb_request *req)
{
	struct usb_composite_dev *cdev;
	struct acc_dev *dev;
	bool disarm = true;
	unsigned long cdev_flags;

	/* Pairs with smp_store_release(&req->complete, ...) on arm/disarm. */
	if (smp_load_acquire(&req->complete) != acc_complete_get_protocol)
		return;

	dev = get_acc_dev();
	if (!dev)
		return;

	cdev = acc_ep0_lookup_cdev(dev, req);
	if (!cdev) {
		put_acc_dev(dev);
		return;
	}

	spin_lock_irqsave(&cdev->lock, cdev_flags);
	if (cdev->req != req || req->complete != acc_complete_get_protocol ||
	    req->context != cdev || req->status == -EINPROGRESS) {
		spin_unlock_irqrestore(&cdev->lock, cdev_flags);
		put_acc_dev(dev);
		return;
	}
	spin_lock(&dev->lock);
	acc_ep0_take_ctx(dev, req, ACC_EP0_GET_PROTOCOL, NULL);
	if (dev->ep0_ctx.req == req) {
		disarm = false;
	} else if (dev->ep0_req == req && dev->ep0_cdev == cdev) {
		dev->ep0_cdev = NULL;
		dev->ep0_req = NULL;
	}
	spin_unlock(&dev->lock);
	if (disarm)
		acc_ep0_disarm_locked(cdev, req);
	spin_unlock_irqrestore(&cdev->lock, cdev_flags);
	put_acc_dev(dev);
}

static bool acc_ep0_is_data_complete(void (*complete)(struct usb_ep *ep,
						      struct usb_request *req))
{
	return complete == acc_complete_get_protocol ||
	       complete == acc_complete_set_string ||
	       complete == acc_complete_set_hid_report_desc ||
	       complete == acc_complete_send_hid_event;
}

static bool acc_is_vendor_request(const struct usb_ctrlrequest *ctrl)
{
	if (ctrl->bRequestType == (USB_DIR_OUT | USB_TYPE_VENDOR)) {
		switch (ctrl->bRequest) {
		case ACCESSORY_START:
		case ACCESSORY_SEND_STRING:
		case ACCESSORY_SET_AUDIO_MODE:
		case ACCESSORY_REGISTER_HID:
		case ACCESSORY_UNREGISTER_HID:
		case ACCESSORY_SET_HID_REPORT_DESC:
		case ACCESSORY_SEND_HID_EVENT:
			return true;
		}
	} else if (ctrl->bRequestType == (USB_DIR_IN | USB_TYPE_VENDOR) &&
		   ctrl->bRequest == ACCESSORY_GET_PROTOCOL) {
		return true;
	}
	return false;
}

int acc_ctrlrequest(struct usb_composite_dev *cdev,
				const struct usb_ctrlrequest *ctrl)
{
	struct acc_dev *dev;
	struct usb_request *req;
	void (*complete)(struct usb_ep *ep, struct usb_request *req) =
		acc_complete_setup_noop;
	enum acc_ep0_op op = ACC_EP0_NONE;
	u64 op_val = 0;
	u64 gen;
	int value = -EOPNOTSUPP;
	struct acc_hid_dev *hid;
	int offset;
	u8 b_requestType = ctrl->bRequestType;
	u8 b_request = ctrl->bRequest;
	u16 w_index = le16_to_cpu(ctrl->wIndex);
	u16 w_value = le16_to_cpu(ctrl->wValue);
	u16 w_length = le16_to_cpu(ctrl->wLength);
	unsigned long flags;

	if (!cdev || !cdev->gadget || !cdev->gadget->ep0 ||
	    !cdev->req || !cdev->req->buf)
		return -EINVAL;

	if (!acc_is_vendor_request(ctrl)) {
		VDBG(cdev,
		     "unknown class-specific control req %02x.%02x v%04x i%04x l%u\n",
		     ctrl->bRequestType, ctrl->bRequest,
		     w_value, w_index, w_length);
		return -EOPNOTSUPP;
	}

	if (w_length > USB_COMP_EP0_BUFSIZ) {
		if (ctrl->bRequestType & USB_DIR_IN)
			w_length = USB_COMP_EP0_BUFSIZ;
		else
			return -EINVAL;
	}

	dev = get_acc_dev();
	/*
	 * If instance is not created which is the case in power off charging
	 * mode, dev will be NULL. Hence return error if it is the case.
	 */
	if (!dev)
		return -ENODEV;

	/*
	 * Serialize AOA ep0 admission, command updates, and cdev->req arming
	 * under cdev->lock -> dev->lock. Do not reject on cdev->setup_pending
	 * alone, because composite_ep0_queue() can leave it stuck true on UDCs
	 * that complete synchronously or skip delayed-status giveback.
	 */
	spin_lock_irqsave(&cdev->lock, flags);
	if (cdev->delayed_status) {
		spin_unlock_irqrestore(&cdev->lock, flags);
		put_acc_dev(dev);
		return -EBUSY;
	}
	spin_lock(&dev->lock);
	if (dev->cleanup) {
		value = -ENODEV;
		goto err_unlock;
	}
	if (dev->ep0_ctx.req) {
		if (dev->ep0_ctx.req == cdev->req &&
		    !acc_ep0_is_data_complete(cdev->req->complete)) {
			dev->ep0_ctx.req = NULL;
			dev->ep0_ctx.op = ACC_EP0_NONE;
		} else {
			value = -EBUSY;
			goto err_unlock;
		}
	}
	/* Also reject if a prior AOA data-stage transfer is still in flight. */
	if (acc_ep0_is_data_complete(cdev->req->complete) &&
	    cdev->req->context == cdev &&
	    cdev->req->status == -EINPROGRESS) {
		value = -EBUSY;
		goto err_unlock;
	}

	if (b_requestType == (USB_DIR_OUT | USB_TYPE_VENDOR)) {
		if (b_request == ACCESSORY_START) {
			if (w_length != 0) {
				value = -EINVAL;
				goto err_unlock;
			}
			dev->start_requested = 1;
			schedule_delayed_work(&dev->start_work,
					      msecs_to_jiffies(10));
			value = 0;
		} else if (b_request == ACCESSORY_SEND_STRING) {
			char *string_dest = acc_string_dest(dev, w_index);

			if (!string_dest) {
				value = -EINVAL;
				goto err_unlock;
			}
			if (w_length == 0) {
				/*
				 * Handle empty strings inline so a 0-length
				 * status stage uses acc_complete_setup_noop()
				 * and never acquires cdev->lock under UDCs
				 * (such as cdns3) that hold their lock across
				 * status-stage giveback.
				 */
				string_dest[0] = '\0';
				schedule_work(&dev->sendstring_work);
			} else {
				op = ACC_EP0_STRING;
				op_val = w_index;
				complete = acc_complete_set_string;
			}
			value = w_length;
		} else if (b_request == ACCESSORY_SET_AUDIO_MODE) {
			if (w_index != 0 || w_length != 0) {
				value = -EINVAL;
				goto err_unlock;
			}
			dev->audio_mode = w_value;
			value = 0;
		} else if (b_request == ACCESSORY_REGISTER_HID) {
			if (w_length != 0) {
				value = -EINVAL;
				goto err_unlock;
			}
			value = acc_register_hid_locked(dev, w_value, w_index);
		} else if (b_request == ACCESSORY_UNREGISTER_HID) {
			if (w_length != 0) {
				value = -EINVAL;
				goto err_unlock;
			}
			value = acc_unregister_hid_locked(dev, w_value);
		} else if (b_request == ACCESSORY_SET_HID_REPORT_DESC) {
			if (w_length == 0) {
				value = -EINVAL;
				goto err_unlock;
			}
			offset = w_index;
			hid = acc_hid_get(&dev->new_hid_list, w_value);
			if (!hid || hid->initializing ||
			    offset != hid->report_desc_offset ||
			    offset + w_length > hid->report_desc_len) {
				value = -EINVAL;
				goto err_unlock;
			}
			op = ACC_EP0_HID_DESC;
			op_val = hid->token;
			complete = acc_complete_set_hid_report_desc;
			value = w_length;
		} else if (b_request == ACCESSORY_SEND_HID_EVENT) {
			if (w_length == 0) {
				value = -EINVAL;
				goto err_unlock;
			}
			hid = acc_hid_get(&dev->hid_list, w_value);
			if (!hid) {
				value = -EINVAL;
				goto err_unlock;
			}
			op = ACC_EP0_HID_EVENT;
			op_val = hid->token;
			complete = acc_complete_send_hid_event;
			value = w_length;
		}
	} else if (b_requestType == (USB_DIR_IN | USB_TYPE_VENDOR)) {
		if (b_request == ACCESSORY_GET_PROTOCOL) {
			schedule_work(&dev->getprotocol_work);
			*((__le16 *)cdev->req->buf) =
				cpu_to_le16(PROTOCOL_VERSION);
			value = min_t(u16, w_length, sizeof(u16));
			if (value > 0) {
				op = ACC_EP0_GET_PROTOCOL;
				complete = acc_complete_get_protocol;
			}
			/* clear any string left over from a previous session */
			memset(dev->manufacturer, 0, sizeof(dev->manufacturer));
			memset(dev->model, 0, sizeof(dev->model));
			memset(dev->description, 0, sizeof(dev->description));
			memset(dev->version, 0, sizeof(dev->version));
			memset(dev->uri, 0, sizeof(dev->uri));
			memset(dev->serial, 0, sizeof(dev->serial));
			dev->start_requested = 0;
			dev->audio_mode = 0;
		}
	}

	if (value < 0)
		goto err_unlock;

	req = cdev->req;
	gen = ++dev->ep0_gen;
	if (complete != acc_complete_setup_noop) {
		dev->ep0_cdev = cdev;
		dev->ep0_req = req;
	} else if (dev->ep0_req == req) {
		dev->ep0_cdev = NULL;
		dev->ep0_req = NULL;
	}
	if (op != ACC_EP0_NONE) {
		dev->ep0_ctx.req = req;
		dev->ep0_ctx.op = op;
		dev->ep0_ctx.val = op_val;
	}
	spin_unlock(&dev->lock);

	WRITE_ONCE(req->context, cdev);
	req->zero = 0;
	req->length = value;
	req->actual = 0;
	req->status = -EINPROGRESS;
	/* Pairs with smp_load_acquire(&req->complete) in ep0 completions. */
	smp_store_release(&req->complete, complete);
	cdev->gadget->ep0->driver_data = cdev;
	cdev->setup_pending = true;
	spin_unlock_irqrestore(&cdev->lock, flags);

	value = usb_ep_queue(cdev->gadget->ep0, req, GFP_ATOMIC);
	if (value < 0) {
		bool disarm;

		ERROR(cdev, "%s setup response queue error\n", __func__);
		spin_lock_irqsave(&cdev->lock, flags);
		spin_lock(&dev->lock);
		disarm = (dev->ep0_gen == gen);
		if (disarm) {
			if (op != ACC_EP0_NONE && dev->ep0_ctx.req == req) {
				dev->ep0_ctx.req = NULL;
				dev->ep0_ctx.op = ACC_EP0_NONE;
			}
			if (dev->ep0_req == req && dev->ep0_cdev == cdev) {
				dev->ep0_cdev = NULL;
				dev->ep0_req = NULL;
			}
		}
		spin_unlock(&dev->lock);
		if (disarm && !cdev->delayed_status && cdev->req == req &&
		    req->complete == complete && req->context == cdev)
			acc_ep0_disarm_locked(cdev, req);
		spin_unlock_irqrestore(&cdev->lock, flags);
	}
	put_acc_dev(dev);
	return value;

err_unlock:
	spin_unlock(&dev->lock);
	spin_unlock_irqrestore(&cdev->lock, flags);
	put_acc_dev(dev);
	return value;
}
EXPORT_SYMBOL_GPL(acc_ctrlrequest);

int acc_ctrlrequest_composite(struct usb_composite_dev *cdev,
			      const struct usb_ctrlrequest *ctrl)
{
	return acc_ctrlrequest(cdev, ctrl);
}
EXPORT_SYMBOL_GPL(acc_ctrlrequest_composite);

static int
__acc_function_bind(struct usb_configuration *c,
			struct usb_function *f, bool configfs)
{
	struct usb_composite_dev *cdev = c->cdev;
	struct acc_dev	*dev = func_to_dev(f);
	unsigned long		flags;
	int			id;
	int			ret;

	DBG(cdev, "acc_function_bind dev: %p\n", dev);

	if (configfs) {
		if (acc_string_defs[INTERFACE_STRING_INDEX].id == 0) {
			ret = usb_string_id(c->cdev);
			if (ret < 0)
				return ret;
			acc_string_defs[INTERFACE_STRING_INDEX].id = ret;
			acc_interface_desc.iInterface = ret;
		}
		dev->cdev = c->cdev;
	}

	spin_lock_irqsave(&dev->lock, flags);
	dev->start_requested = 0;
	spin_unlock_irqrestore(&dev->lock, flags);

	/* allocate interface ID(s) */
	id = usb_interface_id(c, f);
	if (id < 0) {
		if (configfs)
			dev->cdev = NULL;
		return id;
	}
	acc_interface_desc.bInterfaceNumber = id;

	/* allocate endpoints */
	ret = create_bulk_endpoints(dev, &acc_fullspeed_in_desc,
			&acc_fullspeed_out_desc);
	if (ret) {
		if (configfs)
			dev->cdev = NULL;
		return ret;
	}

	/* support high speed hardware */
	acc_highspeed_in_desc.bEndpointAddress =
		acc_fullspeed_in_desc.bEndpointAddress;
	acc_highspeed_out_desc.bEndpointAddress =
		acc_fullspeed_out_desc.bEndpointAddress;

	/* support super speed hardware */
	acc_superspeed_in_desc.bEndpointAddress =
		acc_fullspeed_in_desc.bEndpointAddress;
	acc_superspeed_out_desc.bEndpointAddress =
		acc_fullspeed_out_desc.bEndpointAddress;

	/* support super speed plus hardware */
	acc_superspeedplus_in_desc.bEndpointAddress =
		acc_fullspeed_in_desc.bEndpointAddress;
	acc_superspeedplus_out_desc.bEndpointAddress =
		acc_fullspeed_out_desc.bEndpointAddress;

	DBG(cdev, "%s speed %s: IN/%s, OUT/%s\n",
			gadget_is_dualspeed(c->cdev->gadget) ? "dual" : "full",
			f->name, dev->ep_in->name, dev->ep_out->name);
	return 0;
}

static int
acc_function_bind_configfs(struct usb_configuration *c,
			struct usb_function *f) {
	return __acc_function_bind(c, f, true);
}

static void
kill_all_hid_devices(struct acc_dev *dev)
{
	struct acc_hid_dev *hid, *temp;
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	list_for_each_entry_safe(hid, temp, &dev->hid_list, list)
		acc_hid_kill(dev, hid);
	list_for_each_entry_safe(hid, temp, &dev->new_hid_list, list)
		acc_hid_kill(dev, hid);
	acc_schedule_hid_work(dev);
	spin_unlock_irqrestore(&dev->lock, flags);
}

static void
acc_hid_unbind(struct acc_dev *dev)
{
	kill_all_hid_devices(dev);
	spin_lock_irq(&dev->lock);
	wait_event_lock_irq(dev->hid_wq, !acc_hid_any_dead_busy(dev),
			    dev->lock);
	spin_unlock_irq(&dev->lock);
	flush_work(&dev->hid_work);
}

static void
acc_function_unbind(struct usb_configuration *c, struct usb_function *f)
{
	struct acc_dev	*dev = func_to_dev(f);
	struct usb_ep *ep_in, *ep_out;
	struct usb_request *req;
	int i;

	spin_lock_irq(&dev->ep_lock);
	spin_lock(&dev->lock);
	dev->online = 0;
	spin_unlock(&dev->lock);
	if (dev->ep_in)
		usb_ep_disable(dev->ep_in);
	if (dev->ep_out)
		usb_ep_disable(dev->ep_out);
	spin_unlock_irq(&dev->ep_lock);

	wake_up(&dev->read_wq);
	wake_up(&dev->write_wq);

	/* Drain active readers, writers, and UDC-owned requests before free. */
	spin_lock_irq(&dev->lock);
	wait_event_lock_irq(dev->read_wq,
			    !dev->rx_busy && !dev->rx_in_flight, dev->lock);
	wait_event_lock_irq(dev->write_wq, !dev->tx_pending, dev->lock);
	dev->rx_done = 0;
	spin_unlock_irq(&dev->lock);

	spin_lock_irq(&dev->ep_lock);
	ep_in = dev->ep_in;
	ep_out = dev->ep_out;
	dev->ep_in = NULL;
	dev->ep_out = NULL;
	dev->cdev = NULL;
	spin_unlock_irq(&dev->ep_lock);

	if (ep_in) {
		while ((req = req_get(dev, &dev->tx_idle)))
			acc_request_free(req, ep_in);
		usb_ep_autoconfig_release(ep_in);
	}
	if (ep_out) {
		for (i = 0; i < RX_REQ_MAX; i++) {
			acc_request_free(dev->rx_req[i], ep_out);
			dev->rx_req[i] = NULL;
		}
		usb_ep_autoconfig_release(ep_out);
	}

	acc_hid_unbind(dev);
}

static void acc_getprotocol_work(struct work_struct *data)
{
	char *envp[2] = { "ACCESSORY=GETPROTOCOL", NULL };

	kobject_uevent_env(&acc_device.this_device->kobj, KOBJ_CHANGE, envp);
}

static void acc_sendstring_work(struct work_struct *data)
{
	char *envp[2] = { "ACCESSORY=SENDSTRING", NULL };

	kobject_uevent_env(&acc_device.this_device->kobj, KOBJ_CHANGE, envp);
}

static void acc_start_work(struct work_struct *data)
{
	char *envp[2] = { "ACCESSORY=START", NULL };

	kobject_uevent_env(&acc_device.this_device->kobj, KOBJ_CHANGE, envp);
}

static int acc_hid_init(struct acc_hid_dev *hdev)
{
	struct hid_device *hid;
	unsigned int max_in_report_size = 0;
	unsigned long flags;
	int ret;

	hid = hid_allocate_device();
	if (IS_ERR(hid))
		return PTR_ERR(hid);

	hid->ll_driver = &acc_hid_ll_driver;
	hid->dev.parent = acc_device.this_device;

	hid->bus = BUS_USB;
	hid->vendor = HID_ANY_ID;
	hid->product = HID_ANY_ID;
	hid->driver_data = hdev;
	ret = hid_add_device(hid);
	if (ret) {
		pr_err_ratelimited("can't add hid device: %d\n", ret);
		hid_destroy_device(hid);
		return ret;
	}

	down(&hid->driver_input_lock);
	if (!(hid->status & HID_STAT_PARSED) ||
	    acc_hid_check_reports(hid, &max_in_report_size)) {
		up(&hid->driver_input_lock);
		hid_destroy_device(hid);
		return -EINVAL;
	}
	spin_lock_irqsave(&hdev->dev->lock, flags);
	hdev->max_in_report_size = max_in_report_size;
	spin_unlock_irqrestore(&hdev->dev->lock, flags);
	up(&hid->driver_input_lock);
	hdev->hid = hid;
	return 0;
}

static void acc_hid_delete(struct acc_dev *dev, struct acc_hid_dev *hid)
{
	unsigned long flags;

	kfree(hid->report_desc);
	kfree(hid);

	spin_lock_irqsave(&dev->lock, flags);
	dev->hid_count--;
	spin_unlock_irqrestore(&dev->lock, flags);
}

/* Unregister and free HID devices that are on a private list. */
static void acc_hid_reap(struct acc_dev *dev, struct list_head *dead_list)
{
	struct acc_hid_dev *hid, *temp;

	list_for_each_entry_safe(hid, temp, dead_list, list) {
		list_del(&hid->list);
		if (hid->hid)
			hid_destroy_device(hid->hid);
		acc_hid_delete(dev, hid);
	}
}

static void acc_hid_work(struct work_struct *data)
{
	struct acc_dev *dev = container_of(data, struct acc_dev, hid_work);
	struct acc_hid_dev *hid;
	unsigned long flags;
	LIST_HEAD(dead_list);

	spin_lock_irqsave(&dev->lock, flags);

	/*
	 * Keep devices on new_hid_list while registering so disconnect or
	 * unregister can mark them dead. Bounded by ACC_MAX_HID_DEVICES since
	 * hid_count only drops in acc_hid_reap() below.
	 */
	while (!dev->cleanup) {
		bool found = false;
		int ret;

		list_for_each_entry(hid, &dev->new_hid_list, list) {
			if (!hid->dead &&
			    hid->report_desc_offset == hid->report_desc_len) {
				found = true;
				break;
			}
		}
		if (!found)
			break;

		hid->initializing = true;
		spin_unlock_irqrestore(&dev->lock, flags);

		ret = acc_hid_init(hid);
		if (ret)
			pr_err_ratelimited("can't add HID device %d\n", hid->id);

		spin_lock_irqsave(&dev->lock, flags);
		hid->initializing = false;
		if (ret || hid->dead || dev->cleanup) {
			hid->dead = true;
			list_move(&hid->list, &dead_list);
		} else {
			list_move(&hid->list, &dev->hid_list);
		}
	}

	list_splice_init(&dev->dead_hid_list, &dead_list);
	spin_unlock_irqrestore(&dev->lock, flags);

	acc_hid_reap(dev, &dead_list);
}

static int acc_function_set_alt(struct usb_function *f,
		unsigned intf, unsigned alt)
{
	struct acc_dev	*dev = func_to_dev(f);
	struct usb_composite_dev *cdev = f->config->cdev;
	unsigned long flags;
	int ret;

	DBG(cdev, "acc_function_set_alt intf: %d alt: %d\n", intf, alt);

	if (alt != 0)
		return -EINVAL;

	spin_lock_irqsave(&dev->ep_lock, flags);
	if (!dev->ep_in || !dev->ep_out) {
		ret = -ENODEV;
		goto err_unlock;
	}

	if (dev->ep_in->enabled || dev->ep_out->enabled) {
		int err_in = 0, err_out = 0;

		spin_lock(&dev->lock);
		dev->ep_resetting = true;
		dev->online = 0;
		dev->rx_done = 0;
		if (dev->rx_in_flight)
			dev->rx_discard = true;
		spin_unlock(&dev->lock);
		if (dev->ep_in->enabled)
			err_in = usb_ep_disable(dev->ep_in);
		if (dev->ep_out->enabled)
			err_out = usb_ep_disable(dev->ep_out);
		ret = err_in ?: err_out;
		if (ret)
			goto err_unlock;
	}

	ret = config_ep_by_speed(cdev->gadget, f, dev->ep_in);
	if (ret)
		goto err_unlock;

	ret = usb_ep_enable(dev->ep_in);
	if (ret)
		goto err_unlock;

	ret = config_ep_by_speed(cdev->gadget, f, dev->ep_out);
	if (ret) {
		usb_ep_disable(dev->ep_in);
		goto err_unlock;
	}

	ret = usb_ep_enable(dev->ep_out);
	if (ret) {
		usb_ep_disable(dev->ep_in);
		goto err_unlock;
	}

	spin_lock(&dev->lock);
	/* do not hand data from a previous session to this one */
	dev->rx_done = 0;
	if (dev->rx_in_flight)
		dev->rx_discard = true;
	dev->ep_resetting = false;
	dev->online = 1;
	dev->disconnected = 0; /* if online then not disconnected */
	spin_unlock(&dev->lock);
	spin_unlock_irqrestore(&dev->ep_lock, flags);

	/* readers may be blocked waiting for us to go online */
	wake_up(&dev->read_wq);
	wake_up(&dev->write_wq);
	return 0;

err_unlock:
	spin_lock(&dev->lock);
	if (dev->ep_resetting) {
		acc_set_disconnected(dev);
		dev->ep_resetting = false;
	}
	spin_unlock(&dev->lock);
	spin_unlock_irqrestore(&dev->ep_lock, flags);
	wake_up(&dev->read_wq);
	wake_up(&dev->write_wq);
	return ret;
}

static void acc_function_disable(struct usb_function *f)
{
	struct acc_dev	*dev = func_to_dev(f);
	struct usb_composite_dev	*cdev;
	unsigned long flags;

	spin_lock_irqsave(&dev->ep_lock, flags);
	cdev = dev->cdev;
	if (cdev)
		DBG(cdev, "acc_function_disable\n");
	spin_lock(&dev->lock);
	acc_set_disconnected(dev); /* this now only sets disconnected */
	dev->online = 0; /* so now need to clear online flag here too */
	dev->rx_done = 0;
	if (dev->rx_in_flight)
		dev->rx_discard = true;
	spin_unlock(&dev->lock);
	if (dev->ep_in)
		usb_ep_disable(dev->ep_in);
	if (dev->ep_out)
		usb_ep_disable(dev->ep_out);
	if (cdev)
		VDBG(cdev, "%s disabled\n", dev->function.name);
	spin_unlock_irqrestore(&dev->ep_lock, flags);

	/* readers and writers may be blocked waiting on a request */
	wake_up(&dev->read_wq);
	wake_up(&dev->write_wq);
}

static int acc_setup(void)
{
	struct acc_dev *dev;
	unsigned long flags;
	int ret;

	mutex_lock(&acc_setup_lock);
	if (_acc_dev) {
		ret = -EBUSY;
		goto err_unlock;
	}

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev) {
		ret = -ENOMEM;
		goto err_unlock;
	}

	kref_init(&dev->kref);
	spin_lock_init(&dev->lock);
	spin_lock_init(&dev->ep_lock);
	init_waitqueue_head(&dev->read_wq);
	init_waitqueue_head(&dev->write_wq);
	init_waitqueue_head(&dev->hid_wq);
	atomic_set(&dev->open_excl, 0);
	INIT_LIST_HEAD(&dev->tx_idle);
	INIT_LIST_HEAD(&dev->hid_list);
	INIT_LIST_HEAD(&dev->new_hid_list);
	INIT_LIST_HEAD(&dev->dead_hid_list);
	INIT_DELAYED_WORK(&dev->start_work, acc_start_work);
	INIT_WORK(&dev->hid_work, acc_hid_work);
	INIT_WORK(&dev->getprotocol_work, acc_getprotocol_work);
	INIT_WORK(&dev->sendstring_work, acc_sendstring_work);

	/* misc_deregister() does not reset minor back to MISC_DYNAMIC_MINOR */
	acc_device.minor = MISC_DYNAMIC_MINOR;
	ret = misc_register(&acc_device);
	if (ret)
		goto err_free_dev;

	spin_lock_irqsave(&acc_dev_lock, flags);
	_acc_dev = dev;
	spin_unlock_irqrestore(&acc_dev_lock, flags);
	mutex_unlock(&acc_setup_lock);
	return 0;

err_free_dev:
	kfree(dev);
	pr_err("USB accessory gadget driver failed to initialize\n");
err_unlock:
	mutex_unlock(&acc_setup_lock);
	return ret;
}

void acc_disconnect(void)
{
	struct acc_dev *dev = get_acc_dev();
	unsigned long flags;

	if (!dev)
		return;

	spin_lock_irqsave(&dev->lock, flags);
	dev->ep0_ctx.req = NULL;
	dev->ep0_ctx.op = ACC_EP0_NONE;
	spin_unlock_irqrestore(&dev->lock, flags);

	/* unregister all HID devices if USB is disconnected */
	kill_all_hid_devices(dev);
	put_acc_dev(dev);
}
EXPORT_SYMBOL_GPL(acc_disconnect);

void acc_ep0_unbind(struct usb_composite_dev *cdev)
{
	struct acc_dev *dev = get_acc_dev();
	unsigned long flags;

	if (!dev)
		return;

	spin_lock_irqsave(&dev->lock, flags);
	if (dev->ep0_cdev == cdev) {
		dev->ep0_cdev = NULL;
		dev->ep0_req = NULL;
	}
	spin_unlock_irqrestore(&dev->lock, flags);
	put_acc_dev(dev);
}
EXPORT_SYMBOL_GPL(acc_ep0_unbind);

static void acc_cleanup(void)
{
	struct acc_dev *dev;
	unsigned long flags;
	LIST_HEAD(dead_list);

	mutex_lock(&acc_setup_lock);
	spin_lock_irqsave(&acc_dev_lock, flags);
	dev = _acc_dev;
	_acc_dev = NULL;
	spin_unlock_irqrestore(&acc_dev_lock, flags);
	if (!dev) {
		mutex_unlock(&acc_setup_lock);
		return;
	}

	spin_lock_irqsave(&dev->lock, flags);
	dev->cleanup = true;
	spin_unlock_irqrestore(&dev->lock, flags);
	wake_up(&dev->read_wq);
	wake_up(&dev->write_wq);

	kill_all_hid_devices(dev);

	cancel_delayed_work_sync(&dev->start_work);
	cancel_work_sync(&dev->getprotocol_work);
	cancel_work_sync(&dev->sendstring_work);
	cancel_work_sync(&dev->hid_work);

	/* Reap HID devices before deregistering their parent misc device. */
	spin_lock_irq(&dev->lock);
	wait_event_lock_irq(dev->hid_wq, !acc_hid_any_dead_busy(dev),
			    dev->lock);
	list_splice_init(&dev->hid_list, &dead_list);
	list_splice_init(&dev->new_hid_list, &dead_list);
	list_splice_init(&dev->dead_hid_list, &dead_list);
	spin_unlock_irq(&dev->lock);
	acc_hid_reap(dev, &dead_list);

	misc_deregister(&acc_device);
	mutex_unlock(&acc_setup_lock);
	put_acc_dev(dev); /* Pairs with kref_init() in acc_setup() */
}
static struct acc_instance *to_acc_instance(struct config_item *item)
{
	return container_of(to_config_group(item), struct acc_instance,
		func_inst.group);
}

static void acc_attr_release(struct config_item *item)
{
	struct acc_instance *fi_acc = to_acc_instance(item);

	usb_put_function_instance(&fi_acc->func_inst);
}

static struct configfs_item_operations acc_item_ops = {
	.release        = acc_attr_release,
};

static struct config_item_type acc_func_type = {
	.ct_item_ops    = &acc_item_ops,
	.ct_owner       = THIS_MODULE,
};

static struct acc_instance *to_fi_acc(struct usb_function_instance *fi)
{
	return container_of(fi, struct acc_instance, func_inst);
}

static int acc_set_inst_name(struct usb_function_instance *fi, const char *name)
{
	struct acc_instance *fi_acc;
	char *ptr;
	int name_len;

	name_len = strlen(name) + 1;
	if (name_len > MAX_INST_NAME_LEN)
		return -ENAMETOOLONG;

	ptr = kstrndup(name, name_len, GFP_KERNEL);
	if (!ptr)
		return -ENOMEM;

	fi_acc = to_fi_acc(fi);
	kfree(fi_acc->name);
	fi_acc->name = ptr;
	return 0;
}

static void acc_free_inst(struct usb_function_instance *fi)
{
	struct acc_instance *fi_acc;

	fi_acc = to_fi_acc(fi);
	kfree(fi_acc->name);
	acc_cleanup();
	kfree(fi_acc);
}

static struct usb_function_instance *acc_alloc_inst(void)
{
	struct acc_instance *fi_acc;
	int err;

	fi_acc = kzalloc(sizeof(*fi_acc), GFP_KERNEL);
	if (!fi_acc)
		return ERR_PTR(-ENOMEM);
	fi_acc->func_inst.set_inst_name = acc_set_inst_name;
	fi_acc->func_inst.free_func_inst = acc_free_inst;

	err = acc_setup();
	if (err) {
		kfree(fi_acc);
		return ERR_PTR(err);
	}

	config_group_init_type_name(&fi_acc->func_inst.group,
					"", &acc_func_type);
	return  &fi_acc->func_inst;
}

static void acc_free(struct usb_function *f)
{
	struct acc_dev *dev = func_to_dev(f);
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	dev->func_allocated = false;
	spin_unlock_irqrestore(&dev->lock, flags);

	put_acc_dev(dev);
}

static int acc_ctrlrequest_configfs(struct usb_function *f,
				    const struct usb_ctrlrequest *ctrl)
{
	if (f->config != NULL && f->config->cdev != NULL)
		return acc_ctrlrequest(f->config->cdev, ctrl);
	else
		return -ENODEV;
}

static struct usb_function *acc_alloc(struct usb_function_instance *fi)
{
	struct acc_dev *dev = get_acc_dev();
	unsigned long flags;

	if (!dev)
		return ERR_PTR(-ENODEV);

	/* dev->function is a singleton and can only be handed out once */
	spin_lock_irqsave(&dev->lock, flags);
	if (dev->cleanup) {
		spin_unlock_irqrestore(&dev->lock, flags);
		put_acc_dev(dev);
		return ERR_PTR(-ENODEV);
	}
	if (dev->func_allocated) {
		spin_unlock_irqrestore(&dev->lock, flags);
		put_acc_dev(dev);
		return ERR_PTR(-EBUSY);
	}
	dev->func_allocated = true;
	spin_unlock_irqrestore(&dev->lock, flags);

	memset(&dev->function, 0, sizeof(dev->function));
	dev->function.name = "accessory";
	dev->function.strings = acc_strings,
	dev->function.fs_descriptors = fs_acc_descs;
	dev->function.hs_descriptors = hs_acc_descs;
	dev->function.ss_descriptors = ss_acc_descs;
	dev->function.ssp_descriptors = ssp_acc_descs;
	dev->function.bind = acc_function_bind_configfs;
	dev->function.unbind = acc_function_unbind;
	dev->function.set_alt = acc_function_set_alt;
	dev->function.disable = acc_function_disable;
	dev->function.free_func = acc_free;
	dev->function.setup = acc_ctrlrequest_configfs;

	return &dev->function;
}
DECLARE_USB_FUNCTION_INIT(accessory, acc_alloc_inst, acc_alloc);
MODULE_LICENSE("GPL");
