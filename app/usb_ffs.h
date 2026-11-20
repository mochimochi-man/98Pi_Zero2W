/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * usb_ffs.h - Disk Image Reader Mode, the USB side (usb_ffs.c). */
#ifndef USB_FFS_H
#define USB_FFS_H

const char	*usb_ffs_start(const char *dir);	/* the FunctionFS mount; NULL: ready to be bound, else why not */
int		usb_ffs_ejected(void);			/* the host has ejected the disk */
void		usb_ffs_stop(void);			/* after the gadget is off the controller */

#endif
