/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * fdd_link.h - FDD Link: the real drives used from a PC through the USB port (fdd_link.c, win/fddlink/). */
#ifndef FDD_LINK_H
#define FDD_LINK_H

#ifdef __cplusplus
extern "C" {
#endif

/* the serial port up and listened to (the drives found, the machine running): 1 on */
int		fdd_link_listen(void);
int		fdd_link_asked(void);		/* the PC sent a request: the machine should stop for the link */
int		fdd_link_sd_asked(void);	/* the PC asked for the card (P98_USB_SD): SD Card Reader Mode */

/* the mode (the machine stopped): the requests of 98pi_fdd.h on the serial port are answered */
const char	*fdd_link_start(void);		/* NULL: running; else why not */
int		fdd_link_ended(void);		/* the PC asked to end (P98_END, or P98_USB_SD) */
void		fdd_link_stop(void);		/* the port back as it was */

/* the requests of one connection on an open file descriptor, until it closes, P98_END, or *quit; 1 = ended by P98_END */
int		fdd_link_serve(int fd, volatile int *quit);

#ifdef __cplusplus
}
#endif

#endif
