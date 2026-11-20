/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * usb_reader.h - SD Card Reader Mode (usb_reader.c). */
#ifndef USB_READER_H
#define USB_READER_H

#ifdef __cplusplus
extern "C" {
#endif

const char *usb_reader_start(void);	/* NULL: the card is on the USB port; otherwise why not */
int	usb_reader_ejected(void);	/* the PC has ejected the disk */
void	usb_reader_stop(void);		/* the port and the card back as they were */

/* Disk Image Reader Mode: the DOS volume inside the image at `path` (a hard disk image, or a floppy) */
void	usb_reader_image(const char *path, int hard_disk);	/* which image, before the start */
const char *usb_reader_image_start(void);
int	usb_reader_image_ejected(void);
void	usb_reader_image_stop(void);

#ifdef __cplusplus
}
#endif

#endif
