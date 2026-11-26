/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * pal.h - the board layer of 98Pi Zero2W (Linux on a Raspberry Pi Zero 2 W; the same code runs on a PC for the tests). */
#ifndef PAL_H
#define PAL_H

#include <compiler.h>
#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif

/* sys.c */
UINT64	pal_now_us(void);				/* a free-running clock */
void	pal_sleep_us(UINT64 us);
void	pal_thread_setup(pthread_t t, int cpu, int fifo_prio);	/* cpu < 0: any; fifo_prio 0: ordinary scheduling */
void	pal_lock_memory(void);				/* keep every page in RAM: no page faults while the machine runs */
void	*pal_alloc_huge(size_t size);			/* zeroed, on huge pages where the system gives them */

/* log.c: nothing unless built with -DPC98_LOG=ON */
void	pal_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* hostfile_posix.c: the directory the machine's "/NAME" paths are under (the SD card's 98Pi Zero2W folder) */
void	pal_set_root(const char *dir);
const char *pal_root(void);

/* video_drm.c */
int	pal_video_open(int cpu);			/* 0: the picture is on HDMI; -1: no screen */
void	pal_video_close(void);
UINT16	*pal_video_frame(void);				/* the standing 640x480 RGB565 picture */
void	pal_video_size(int *w, int *h, int *hz);
void	pal_video_set_scale(int mode);			/* 0 largest with square dots, 1 largest whole multiple */
int	pal_video_scale(void);
void	pal_video_set_lines(int lines);			/* lines of the picture the next composite makes */
int	pal_video_post_composite(void (*fn)(const void *), const void *arg);
int	pal_video_take_job(void);
int	pal_video_busy(void);
void	pal_video_wait(void);
void	pal_video_present(int lines);
/* the settings window's plane: the screen's own size, ARGB with the colours times alpha, over the picture */
int	pal_video_ui_open(int *w, int *h);		/* 0 ok */
UINT32	*pal_video_ui_begin(void);			/* what to draw into, rows the screen's width apart */
void	pal_video_ui_end(void);				/* show it */
void	pal_video_ui_hide(void);
void	pal_video_ui_patch(int x, int y, int w, int h);	/* only that rectangle of what was drawn, at once */
void	pal_video_ui_keep(int x, int y, int w, int h);	/* the window is closed: show all that was drawn, in that rectangle only */
void	pal_video_cursor(int x, int y);			/* the pointer, shown at that place */

/* input_evdev.c */
void	pal_input_open(int cpu);
void	pal_input_close(void);
int	pal_input_pop(UINT *nkey, int *down);		/* the next key for the machine */
int	pal_input_menu_request(void);
void	pal_input_pointer(int *dx, int *dy, int *buttons, int *wheel, int *presses);	/* the mouse since the last call */
void	pal_input_flush(void);				/* forget what was typed and what is held */
void	pal_input_set_mouse_speed(int percent);		/* the machine's mouse: that percent of the host mouse's movement */
int	pal_input_keyboards(char (*addr)[18], int max);	/* keyboards there now (USB or Bluetooth), the Bluetooth address of each */

/* bt.c: Bluetooth through bluetoothctl */
int	pal_bt_list(void *out, int max, int scan);	/* BtDevice[] (app/ui/menu.h) */
int	pal_bt_pair(const char *addr);
void	pal_bt_remove(const char *addr);
/* the first minute after start: a keyboard or mouse waiting to be paired is paired without the settings window */
void	pal_bt_auto_start(void);
void	pal_bt_auto_stop(void);				/* before the program ends or runs again */

/* audio_alsa.c */
int	pal_audio_open(UINT rate, UINT block_frames);	/* 0 ok */
void	pal_audio_close(void);
void	pal_audio_write(const SINT16 *lr, UINT frames);	/* stereo at the machine's rate; waits while the device is full */
UINT	pal_audio_rate(void);				/* the device's rate */
/* something more for the output, made at the device's rate: fn adds it to each block (stereo) before it goes out */
void	pal_audio_set_mix(void (*fn)(SINT16 *lr, UINT frames));
UINT	pal_audio_queued(void);				/* frames written and not played yet */
void	pal_audio_prime(UINT frames);			/* that much silence */

#ifdef __cplusplus
}
#endif

#endif
