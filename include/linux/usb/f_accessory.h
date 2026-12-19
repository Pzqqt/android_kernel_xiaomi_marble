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

#ifndef __LINUX_USB_F_ACCESSORY_H
#define __LINUX_USB_F_ACCESSORY_H

#include <uapi/linux/usb/f_accessory.h>

#if IS_ENABLED(CONFIG_USB_F_ACC)
struct usb_composite_dev;
struct usb_ctrlrequest;

int acc_ctrlrequest_composite(struct usb_composite_dev *cdev,
			      const struct usb_ctrlrequest *ctrl);
void acc_disconnect(void);
void acc_ep0_unbind(struct usb_composite_dev *cdev);
#endif

#endif /* __LINUX_USB_F_ACCESSORY_H */
