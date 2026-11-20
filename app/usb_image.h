/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * usb_image.h - Disk Image Reader Mode, the image side (usb_image.c): the DOS volume inside a disk image as blocks. */
#ifndef USB_IMAGE_H
#define USB_IMAGE_H

#include <stdint.h>

int		usb_image_open(const char *path, int hard_disk);	/* 1: open; 0: not (usb_image_status says why) */
void		usb_image_close(void);
const char	*usb_image_status(void);
uint32_t	usb_image_blocks(void);
uint32_t	usb_image_block_size(void);
int		usb_image_read_only(void);
int		usb_image_read(uint32_t lba, void *buf, uint32_t bytes);	/* 1: done */
int		usb_image_write(uint32_t lba, const void *buf, uint32_t bytes);
void		usb_image_flush(void);

#endif
