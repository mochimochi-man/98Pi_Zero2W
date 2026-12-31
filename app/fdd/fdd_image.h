/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * fdd_image.h - an HDM image of the disk in a real drive, written straight to the card track by track (fdd_image.c). */
#ifndef FDD_IMAGE_H
#define FDD_IMAGE_H

#ifdef __cplusplus
extern "C" {
#endif

enum { FDI_RUN, FDI_DONE, FDI_CANCELED, FDI_NODISK, FDI_NOT_HDM, FDI_NOFILE, FDI_WRITE, FDI_ERROR };

typedef struct {
	int	state;				/* FDI_* */
	int	cyl, cyls;			/* cylinders written, of */
	int	bad;				/* sectors not read with a good CRC */
} fdd_image_t;

int	fdd_image_start(int pdrv, const char *path);	/* real drive pdrv (1/2) into path (on the card); 1 = started */
void	fdd_image_poll(fdd_image_t *st);
void	fdd_image_cancel(void);			/* it stops after the track it is on; the file is removed */
void	fdd_image_end(void);			/* after it has stopped */

#ifdef __cplusplus
}
#endif

#endif
