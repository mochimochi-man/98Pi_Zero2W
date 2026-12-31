/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * menu.h - the settings window: drawn at the screen's own resolution over the machine's picture, worked with the
 * mouse and the keyboard (menu.c). The machine is stopped while it is open. What the window needs of the board
 * comes through MenuPlatform, so the same window runs on a PC for a look at it (tools/uipreview.c). */
#ifndef UI_MENU_H
#define UI_MENU_H

#include <compiler.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MENU_KEYS	16

typedef struct {
	int	mouse_x, mouse_y;	/* the pointer, in pixels of the window's picture */
	int	buttons;		/* bit 0: the left button is down */
	int	wheel;			/* notches turned since the last poll, away from the user positive */
	int	quit;			/* the program is being stopped: the window closes at once */
	int	link;			/* the PC's emulator asks for the FDD Link: the settings window closes into it */
	int	nkeys;
	struct {
		UINT8	code;		/* PC-98 key number */
		UINT8	down;
	} keys[MENU_KEYS];
} MenuInput;

#define BT_NAME_LEN	48
typedef struct {
	char	addr[18];
	char	name[BT_NAME_LEN];
	UINT8	paired, connected;
} BtDevice;

typedef struct {
	int	width, height;				/* of the picture the window is drawn into */
	UINT32	*(*begin)(void);			/* the picture to draw (ARGB, colours times alpha, rows `width` apart) */
	void	(*end)(void);				/* show it */
	void	(*poll)(MenuInput *in, int wait_ms);	/* what happened since the last call; waits up to wait_ms for something */
	const UINT16 *(*picture)(int *w, int *h);	/* the machine's picture as it was when the window opened (RGB565) */
	int	(*volume)(void);			/* 0..100 */
	void	(*set_volume)(int percent);
	int	(*scale)(void);				/* 0 largest that fits, 1 largest whole multiple */
	void	(*set_scale)(int mode);
	int	(*lamps)(void);
	void	(*set_lamps)(int on);
	void	(*set_speed)(UINT multiple);		/* the CPU clock multiple, at once */
	/* Bluetooth: the devices known (paired, and with scan != 0 those found nearby); returns how many */
	int	(*bt_list)(BtDevice *out, int max, int scan);
	int	(*bt_pair)(const char *addr);		/* 0 = paired and connected */
	void	(*bt_remove)(const char *addr);
} MenuPlatform;

enum { MENU_CLOSED, MENU_RESET, MENU_POWEROFF, MENU_STATE_LOADED, MENU_USB_SD, MENU_USB_IMAGE, MENU_FDD_LINK };
extern int g_menu_usb_drive;		/* MENU_USB_IMAGE: the drive whose image is shown: 0 FDD1, 1 FDD2, 2 HDD */

int	menu_run(const MenuPlatform *p);		/* MENU_*; the settings were saved to 98pi_zero2w.cfg */
/* SD Card Reader Mode or Disk Image Reader Mode (`image`), after the machine has been stopped: start() hands the
 * disk to the USB port (NULL, or why not), ejected() says the PC has let go of it, stop() takes it back. The window
 * says what goes on until the PC ejects the disk or the user asks to go back */
void menu_usb_reader(const MenuPlatform *p, int image, const char *(*start)(void), int (*ejected)(void), void (*stop)(void));
void	menu_save_settings(void);

/* app/main.c */
extern int g_cpu_mode, g_cpu_mode_boot;			/* 0 V30, 1 80286, 2 80386: chosen / running */
extern int g_line200;
extern int g_mouse_speed;				/* the machine's mouse speed: MOUSE_SPEEDS[g_mouse_speed] percent */
#define MOUSE_SPEEDS	{ 25, 50, 75, 100, 150 }
#define MOUSE_SPEED_N	5
#define MOUSE_SPEED_STD	3
extern char g_bios_file[40], g_font_file[40];

#ifdef __cplusplus
}
#endif

#endif
