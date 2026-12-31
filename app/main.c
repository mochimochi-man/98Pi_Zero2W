/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * main.c - 98Pi Zero2W: start-up, the threads and the machine's loop.
 *
 *   CPU 3  the machine (this file's emulate()), alone on its core
 *   CPU 2  the sound: FM / SSG / beeper synthesis and the output to HDMI
 *   CPU 1  the picture: the composite of a frame and its presentation
 *   CPU 0  Linux, input, files
 */
#include <compiler.h>
#include <pc98.h>
#include <kbd.h>
#include <host.h>
#include <hostfile.h>
#include <devices.h>
#include <video.h>
#include <sound.h>
#include <events.h>
#include <cpulink.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include "util/pcstr.h"
#include "media/drives.h"
#include "video/viewint.h"
#include "pal.h"
#include "audio_fx.h"
#include "symphony/symphony.h"
#include "settings.h"
#include "ui/menu.h"
#include "fdd_ext.h"
#include "usb_reader.h"
#include "fdd/fdd_phys.h"
#include "fdd/fdd_link.h"
#include "fdd/fdd_hw.h"
#include <unistd.h>
#include <sys/stat.h>

#define CPU_EMU		3
#define CPU_SOUND	2
#define CPU_VIDEO	1
#define CPU_HOST	0

#define FM_RATE		22050
#define FM_BLOCK_MS	20
#define FM_BLOCK	(FM_RATE * FM_BLOCK_MS / 1000)
#define CPU_MULT_LIMIT	40
#define OUT_TARGET	(FM_RATE * 40 / 1000)	/* what is kept waiting in the output: 40 ms */
#define RS_SLACK	64			/* a resampled block may be a few frames longer */

char g_bios_file[40] = "";
char g_font_file[40] = "";
int g_cpu_mode = 2, g_cpu_mode_boot = 2;	/* 0 V30, 1 80286, 2 80386: chosen / running */
int g_line200;					/* 200-line graphics: 0 dark odd lines, 1 doubled, 2 interpolated */
int g_mouse_speed = MOUSE_SPEED_STD;

static void apply_mouse_speed(void)
{
	static const int pct[MOUSE_SPEED_N] = MOUSE_SPEEDS;

	pal_input_set_mouse_speed(pct[(g_mouse_speed >= 0 && g_mouse_speed < MOUSE_SPEED_N) ? g_mouse_speed : MOUSE_SPEED_STD]);
}

static volatile sig_atomic_t s_quit;
static int s_flat_out;				/* --flat: no real-time wait (measurements) */
static int s_lamps = 1;				/* the drive lamps are wanted */
static int s_end;				/* how the session ends: MENU_RESET, MENU_POWEROFF, 0 = just quit */

/* ---- drive lamps: FDD1, FDD2, CD-ROM and HDD, four small bars down the screen's right edge (the margin beside the
 * picture) on the UI plane. The machine reports an access by setting a bit; once a frame lamps_tick() lights the lamps
 * that were reached and darkens those not reached for LAMP_HOLD_US, and redraws only what changed (a small rectangle
 * of the plane, not the whole of it). All of it runs on the machine's thread. ---- */
#define LAMPS		4
#define LAMP_HOLD_US	80000
static volatile unsigned s_lamp_hit;		/* bit i: lamp i was reached since the last frame */
static UINT64 s_lamp_at[LAMPS];			/* when each was last reached */
static int s_lamp_drawn = -1;			/* the lamps as drawn (bit i: lit), -1 nothing yet */
static int s_lamp_shown;			/* the lamps are on the plane */
static int s_ui_w, s_ui_h;			/* the screen's size, as the UI plane has it */
static int s_lamp_x, s_lamp_y, s_lamp_w, s_lamp_h, s_lamp_bw, s_lamp_bh, s_lamp_gap;

void host_fdd_access(UINT8 drv)
{
	if (drv < 2) {
		s_lamp_hit |= 1u << drv;
	}
}

void host_hdd_access(UINT8 drv)
{
	(void)drv;
	s_lamp_hit |= 8u;
}

void host_cd_access(void)
{
	s_lamp_hit |= 4u;
}

/* draw the lamps (lit: bit i) into the plane's drawing and show that rectangle */
static void lamps_paint(UINT32 *ui, int lit)
{
	static const UINT32 on[LAMPS] = { 0xffff0000u, 0xffff0000u, 0xffffff00u, 0xff00ff00u };	/* red, red, yellow, green */
	static const UINT32 off[LAMPS] = { 0xff310000u, 0xff310000u, 0xff313000u, 0xff003000u };
	int i, y, x;

	for (i = 0; i < LAMPS; i++) {
		const UINT32 c = (lit & (1 << i)) ? on[i] : off[i];

		for (y = 0; y < s_lamp_bh; y++) {
			UINT32 *row = ui + (size_t)(s_lamp_y + i * (s_lamp_bh + s_lamp_gap) + y) * s_ui_w + s_lamp_x;

			for (x = 0; x < s_lamp_bw; x++) {
				row[x] = c;
			}
		}
	}
	s_lamp_drawn = lit;
}

/* the window is closed (or the machine has just started): the lamps on, or nothing */
static void lamps_settle(void)
{
	UINT32 *ui;

	s_lamp_shown = 0;
	if (!s_lamps || pal_video_ui_open(&s_ui_w, &s_ui_h)) {
		pal_video_ui_hide();
		return;
	}
	ui = pal_video_ui_begin();
	s_lamp_bw = ((48 * s_ui_h / 1080) < 2) ? 2 : 48 * s_ui_h / 1080;
	s_lamp_bh = ((8 * s_ui_h / 1080) < 2) ? 2 : 8 * s_ui_h / 1080;
	s_lamp_gap = ((8 * s_ui_h / 1080) < 1) ? 1 : 8 * s_ui_h / 1080;
	s_lamp_w = s_lamp_bw;
	s_lamp_h = LAMPS * s_lamp_bh + (LAMPS - 1) * s_lamp_gap;
	s_lamp_x = s_ui_w - 16 * s_ui_h / 1080 - s_lamp_w;
	s_lamp_y = s_ui_h - 16 * s_ui_h / 1080 - s_lamp_h;
	memset(ui, 0, (size_t)s_ui_w * (size_t)s_ui_h * 4);
	lamps_paint(ui, 0);
	pal_video_ui_keep(s_lamp_x, s_lamp_y, s_lamp_w, s_lamp_h);
	s_lamp_shown = 1;
	memset(s_lamp_at, 0, sizeof(s_lamp_at));
	s_lamp_hit = 0;
}

static void lamps_tick(void)
{
	UINT64 now;
	unsigned hit;
	int lit = 0, i;

	if (!s_lamp_shown) {
		return;
	}
	hit = s_lamp_hit;
	if (!hit && !s_lamp_drawn) {
		return;				/* nothing lit, nothing reached: nothing to do */
	}
	s_lamp_hit = 0;
	now = pal_now_us();
	for (i = 0; i < LAMPS; i++) {
		if (hit & (1u << i)) {
			s_lamp_at[i] = now;
		}
		if (s_lamp_at[i] && now - s_lamp_at[i] < LAMP_HOLD_US) {
			lit |= 1 << i;
		}
	}
	if (lit != s_lamp_drawn) {
		lamps_paint(pal_video_ui_begin(), lit);
		pal_video_ui_patch(s_lamp_x, s_lamp_y, s_lamp_w, s_lamp_h);
#ifdef PAL_LOG
		if (getenv("PAL_LAMP_LOG")) {
			pal_log("lamps: %d%d%d%d at %u ms\n", lit & 1, (lit >> 1) & 1, (lit >> 2) & 1, (lit >> 3) & 1, (unsigned)(now / 1000));
		}
#endif
	}
}

/* ---- sound: the synthesis runs on its own thread (core/sound/mixer.c, asynchronous mode). The machine queues the
 * chips' register changes with their emulated clock and, once a frame, publishes how far it has got and how many
 * samples the emulated time owes the output; the thread renders up to there and writes the blocks out. ---- */
static pthread_t s_snd_thread;
static pthread_mutex_t s_snd_mx;
static pthread_mutex_t s_snd_wake_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_snd_wake = PTHREAD_COND_INITIALIZER;
static int s_snd_woken;
static volatile SINT32 s_snd_owed;		/* samples owed (may go negative) */
static int s_audio_ok;

static void snd_lock_fn(int lock)
{
	if (lock) {
		pthread_mutex_lock(&s_snd_mx);
	}
	else {
		pthread_mutex_unlock(&s_snd_mx);
	}
}

static void snd_wake(void)
{
	pthread_mutex_lock(&s_snd_wake_mx);
	s_snd_woken = 1;
	pthread_cond_signal(&s_snd_wake);
	pthread_mutex_unlock(&s_snd_wake_mx);
}

static void snd_kick_fn(void)			/* the change queue is full: let the thread drain it */
{
	snd_wake();
	pal_sleep_us(500);
}

static int s_fx_ready;
static volatile int s_volume = 100;		/* % */
static int s_mute;				/* PC98_MUTE in the environment: no sound, whatever the volume (tests at night) */

static inline SINT16 clip16(SINT32 s)
{
	return (SINT16)((s > 32767) ? 32767 : (s < -32768) ? -32768 : s);
}

/* a block from the mixer: the effects on the FM mix (the beep past them), the clock-drift correction, the volume */
static void sound_out(const SINT32 *pcm, const SINT32 *dry)
{
	static SINT16 ring[4 * FM_BLOCK], mix[2 * FM_BLOCK], out[2 * (FM_BLOCK + RS_SLACK)];
	static resampler rs = { 0.0f, (float)OUT_TARGET, { 0, 0 } };
	static int fx_was;
	const int fx = audio_get_fx(), vol = s_mute ? 0 : s_volume;
	UINT queued;
	int i, n;

	for (i = 0; i < FM_BLOCK; i++) {
		ring[4 * i] = clip16(pcm[2 * i]);
		ring[4 * i + 1] = clip16(pcm[2 * i + 1]);
		ring[4 * i + 2] = dry ? clip16(dry[2 * i]) : 0;
		ring[4 * i + 3] = dry ? clip16(dry[2 * i + 1]) : 0;
	}
	if (fx != fx_was) {
		if (s_fx_ready) {
			fx_reset();		/* no tail of the old setting into the new */
		}
		fx_was = fx;
	}
	if (fx && fx != 5 && s_fx_ready) {	/* Symphony (5) is added at the output's rate: symphony_mix() */
		fx_process(ring, mix, FM_BLOCK, fx);
	}
	else {
		fx_mix_plain(ring, mix, FM_BLOCK);
	}
	if (!s_audio_ok) {
		return;
	}
	queued = pal_audio_queued();
	if (queued == 0) {			/* starting, or it ran dry: a cushion first */
		pal_audio_prime(OUT_TARGET);
		queued = OUT_TARGET;
		rs.fill_avg = (float)OUT_TARGET;
	}
	n = fx_rs_run(&rs, mix, FM_BLOCK, fx_rs_step(&rs, (float)queued, (float)OUT_TARGET), out);
	if (vol != 100) {
		for (i = 0; i < 2 * n; i++) {
			out[i] = (SINT16)(out[i] * vol / 100);
		}
	}
	pal_audio_write(out, (UINT)n);
}

/* Symphony: the orchestra, added to each block on its way out */
static void symphony_mix(SINT16 *lr, UINT frames)
{
	static int was;
	const int on = audio_get_fx() == 5;

	if (on && !was) {
		symphony_reset();
	}
	was = on;
	if (on) {
		symphony_render(lr, (int)frames, s_mute ? 0 : s_volume);
	}
}

static void *sound_thread(void *arg)
{
	(void)arg;
	while (!s_quit) {
		struct timespec until;
		int guard;

		clock_gettime(CLOCK_REALTIME, &until);
		until.tv_nsec += 10000000;
		if (until.tv_nsec >= 1000000000) {
			until.tv_nsec -= 1000000000;
			until.tv_sec++;
		}
		pthread_mutex_lock(&s_snd_wake_mx);
		if (!s_snd_woken) {
			pthread_cond_timedwait(&s_snd_wake, &s_snd_wake_mx, &until);
		}
		s_snd_woken = 0;
		pthread_mutex_unlock(&s_snd_wake_mx);

		for (guard = 0; guard < 8; guard++) {
			SINT32 pcm[2 * FM_BLOCK], dry[2 * FM_BLOCK];
			const SINT32 *p, *d;

			snd_lock_fn(1);
			if (guard == 0) {
				snd_service();
			}
			/* ...and also whenever the chips have rendered more than a block ahead of the count: the owed
			 * count goes negative and evens it out */
			if (!(__atomic_load_n(&s_snd_owed, __ATOMIC_ACQUIRE) >= FM_BLOCK || snd_pending() >= (UINT)(2 * FM_BLOCK)) ||
			    (p = snd_take()) == NULL) {
				snd_lock_fn(0);
				break;
			}
			d = snd_take_dry();
			memcpy(pcm, p, sizeof(pcm));
			if (d) {
				memcpy(dry, d, sizeof(dry));
			}
			snd_release(p);
			__atomic_sub_fetch(&s_snd_owed, FM_BLOCK, __ATOMIC_ACQ_REL);
			snd_lock_fn(0);
			sound_out(pcm, d ? dry : NULL);		/* may wait for the device: not under the lock */
		}
	}
	return NULL;
}

static void sound_start(void)
{
	pthread_mutexattr_t at;

	pthread_mutexattr_init(&at);
	pthread_mutexattr_settype(&at, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&s_snd_mx, &at);
	s_fx_ready = fx_init(FM_RATE);
	s_audio_ok = (pal_audio_open(FM_RATE, FM_BLOCK + RS_SLACK) == 0);
	if (pthread_create(&s_snd_thread, NULL, sound_thread, NULL)) {
		return;
	}
	pal_thread_setup(s_snd_thread, CPU_SOUND, 10);
	g_snd_kick = snd_kick_fn;
	g_snd_lock = snd_lock_fn;
	snd_lock_fn(1);
	snd_set_async(1);
	snd_lock_fn(0);
}

/* ---- picture ---- */
static int post_composite(void (*fn)(const void *), const void *arg)
{
	pal_video_set_lines((int)g_geom.lines);
	return pal_video_post_composite(fn, arg);
}

/* before the software programs the GDC nothing is composed: show the text VRAM, as the boot of the machine looks */
static void boot_text(UINT16 *fb)
{
	int cx, cy, r, b;

	for (cy = 0; cy < 25; cy++) {
		for (cx = 0; cx < 80; cx++) {
			const UINT8 *glyph = cgrom + 0x80000 + (unsigned)mem[0xa0000 + (cy * 80 + cx) * 2] * 16;

			for (r = 0; r < 16; r++) {
				UINT16 *px = fb + (cy * 16 + r) * 640 + cx * 8;

				for (b = 0; b < 8; b++) {
					px[b] = (glyph[r] & (0x80 >> b)) ? 0xffff : 0x0000;
				}
			}
		}
	}
}

/* ---- the machine ---- */
static int file_exists(const char *path)
{
	HFILE h = hf_open(path);

	if (h == NULL) {
		return 0;
	}
	hf_close(h);
	return 1;
}

static UINT32 cycles_now(void)
{
	return (UINT32)(g_cpu.clocks_done + g_cpu.slice_len - g_cpu.slice_left);
}

/* ---- the settings window (ui/menu.c): what it needs of the board ---- */
static int s_ptr_x, s_ptr_y, s_ptr_btn;
static int s_ptr_owed;				/* presses seen and not shown to the window yet */
static int s_ptr_parked;			/* the pointer is put away in the screen's corner, out of the way, while the mouse
						 * is not in use (the window opened, a key typed); it comes back where it was as
						 * the mouse moves or its button is pressed */

static void ptr_park(int park)
{
	s_ptr_parked = park;
	if (park) {
		pal_video_cursor(s_ui_w, s_ui_h);	/* its tip on the bottom right corner's pixel, the rest past the edge */
	}
	else {
		pal_video_cursor(s_ptr_x, s_ptr_y);
	}
}

static UINT32 *menu_begin(void)
{
	return pal_video_ui_begin();
}

static void menu_end(void)
{
#ifdef PAL_LOG
	static UINT64 last;
	const UINT64 t = pal_now_us();

	pal_video_ui_end();
	if (getenv("PAL_UI_TIME")) {			/* how long the frames take: since the last one, and showing it */
		pal_log("ui frame: %u ms since the last, %u ms to show\n", (unsigned)((t - last) / 1000), (unsigned)((pal_now_us() - t) / 1000));
	}
	last = pal_now_us();
#else
	pal_video_ui_end();
#endif
}

static void menu_poll(MenuInput *in, int wait_ms)
{
	const UINT64 until = pal_now_us() + (UINT64)wait_ms * 1000;

	for (;;) {
		int dx, dy, btn, wheel, down, presses;
		UINT nkey;

		pal_input_pointer(&dx, &dy, &btn, &wheel, &presses);
		s_ptr_owed += presses;
		/* a press and its release may both fall between two polls: the window is shown the button down for one
		 * poll and up for the next, whatever the button is doing by now */
		if (s_ptr_owed > 0) {
			if (s_ptr_btn & 1) {
				btn &= ~1;			/* up first, between two presses */
			}
			else {
				btn |= 1;
				s_ptr_owed--;
			}
		}
		if (dx || dy) {
			s_ptr_x += dx;
			s_ptr_y += dy;
			s_ptr_x = (s_ptr_x < 0) ? 0 : (s_ptr_x >= s_ui_w) ? s_ui_w - 1 : s_ptr_x;
			s_ptr_y = (s_ptr_y < 0) ? 0 : (s_ptr_y >= s_ui_h) ? s_ui_h - 1 : s_ptr_y;
			ptr_park(0);
		}
		else if (s_ptr_parked && (btn & 1) && !(s_ptr_btn & 1)) {
			ptr_park(0);
		}
		in->wheel += wheel;
		while (in->nkeys < MENU_KEYS && pal_input_pop(&nkey, &down)) {
			in->keys[in->nkeys].code = (UINT8)nkey;
			in->keys[in->nkeys].down = (UINT8)down;
			in->nkeys++;
		}
		if (in->nkeys && !s_ptr_parked) {
			ptr_park(1);			/* typing: the pointer out of the way */
		}
		if (pal_input_menu_request() && in->nkeys + 2 <= MENU_KEYS) {	/* the key that opened the window goes back, as Esc does */
			in->keys[in->nkeys].code = 0x00;
			in->keys[in->nkeys++].down = 1;
			in->keys[in->nkeys].code = 0x00;
			in->keys[in->nkeys++].down = 0;
		}
		if (s_quit) {
			in->quit = 1;
		}
		if (fdd_link_asked() || fdd_link_sd_asked()) {
			in->link = 1;
		}
		if (dx || dy || wheel || in->nkeys || btn != s_ptr_btn || s_quit || pal_now_us() >= until) {
			s_ptr_btn = btn;
			break;
		}
		pal_sleep_us(4000);
	}
	in->mouse_x = s_ptr_parked ? -1 : s_ptr_x;	/* put away: over nothing */
	in->mouse_y = s_ptr_parked ? -1 : s_ptr_y;
	in->buttons = s_ptr_btn;
}

static const UINT16 *menu_picture(int *w, int *h)
{
	*w = 640;
	*h = ((int)g_geom.lines > 400) ? 480 : 400;
	return pal_video_frame();
}

static int menu_volume(void) { return s_volume; }
static void menu_set_volume(int v) { s_volume = v; }
static int menu_scale(void) { return pal_video_scale(); }
static int menu_lamps(void) { return s_lamps; }
static void menu_set_lamps(int on) { s_lamps = on; }

static void menu_set_scale(int mode)
{
	pal_video_set_scale(mode);
	pal_video_wait();
	pal_video_present((int)g_geom.lines);		/* the picture at its new size, under the window */
}

/* the CPU clock multiple, at once: every clocked part of the machine follows */
static void menu_set_speed(UINT mul)
{
	const UINT old = g_mach.clock_mul;

	mul = (mul < 1) ? 1 : (mul > CPU_MULT_LIMIT) ? CPU_MULT_LIMIT : mul;
	g_mach.clock_mul = g_settings.clock_mul = mul;
	g_mach.cpu_clock = g_mach.base_clock * mul;
	ev_rescale(old, mul);
	snd_lock(1);
	snd_clock_changed();
	snd_lock(0);
	kbd_changeclock();
	mouse_changeclock();
	gdc_timing();
}

/* the window, with the machine stopped. Returns MENU_* */
static int run_menu(void)
{
	MenuPlatform p;
	int r;

	pal_video_wait();				/* the frame on its way is on the screen */
	if (pal_video_ui_open(&s_ui_w, &s_ui_h)) {
		return MENU_CLOSED;			/* no screen: nothing to show it on */
	}
	keyunit_release_all();				/* the keys held go up: their releases come to the window */
	pal_input_flush();
	s_ptr_x = s_ui_w / 2;
	s_ptr_y = s_ui_h / 2;
	s_ptr_btn = 0;
	s_ptr_owed = 0;
	ptr_park(1);					/* until the mouse is used */
	memset(&p, 0, sizeof(p));
	p.width = s_ui_w;
	p.height = s_ui_h;
	p.begin = menu_begin;
	p.end = menu_end;
	p.poll = menu_poll;
	p.picture = menu_picture;
	p.volume = menu_volume;
	p.set_volume = menu_set_volume;
	p.scale = menu_scale;
	p.set_scale = menu_set_scale;
	p.lamps = menu_lamps;
	p.set_lamps = menu_set_lamps;
	p.set_speed = menu_set_speed;
	p.bt_list = (int (*)(BtDevice *, int, int))pal_bt_list;
	p.bt_pair = pal_bt_pair;
	p.bt_remove = pal_bt_remove;
	r = menu_run(&p);
	lamps_settle();
	pal_input_flush();
	if (r == MENU_STATE_LOADED) {
		video_redraw_all();
	}
	return r;
}

/* what the PC asked for, with no screen to show it on: it runs until the PC ends it */
static void reader_headless(const char *(*start)(void), int (*ended)(void), void (*stop)(void))
{
	s_quit = 0;				/* the machine's thread set it on its way out; a signal sets it again */
	if (start() != NULL) {
		return;
	}
	while (!ended() && !s_quit) {
		pal_sleep_us(100000);
	}
	stop();
}

/* SD Card Reader Mode or Disk Image Reader Mode, with the machine stopped and its images closed */
static void run_reader(void)
{
	MenuPlatform p;

	if (pal_video_ui_open(&s_ui_w, &s_ui_h)) {
		if (s_end == MENU_FDD_LINK) {		/* the PC's emulator asked for the drives */
			reader_headless(fdd_link_start, fdd_link_ended, fdd_link_stop);
		}
		else if (s_end == MENU_USB_SD) {	/* ... or for the card */
			reader_headless(usb_reader_start, usb_reader_ejected, usb_reader_stop);
		}
		pal_log("usb reader: no window\n");
		return;
	}
	pal_input_flush();
	ptr_park(1);
	memset(&p, 0, sizeof(p));
	p.width = s_ui_w;
	p.height = s_ui_h;
	p.begin = menu_begin;
	p.end = menu_end;
	p.poll = menu_poll;
	p.picture = menu_picture;
	s_quit = 0;					/* the machine's thread set it on its way out; a signal sets it again */
	if (s_end == MENU_USB_IMAGE) {
		const char *name = (g_menu_usb_drive == 2) ? (const char *)g_settings.hdd_image[0] : (const char *)g_settings.fdd_image[g_menu_usb_drive];
		char path[MAX_PATH * 2];

		snprintf(path, sizeof(path), "%s%s", pal_root(), name);
		usb_reader_image(path, g_menu_usb_drive == 2);
		menu_usb_reader(&p, 1, usb_reader_image_start, usb_reader_image_ejected, usb_reader_image_stop);
	}
	else if (s_end == MENU_FDD_LINK) {
		menu_usb_reader(&p, 2, fdd_link_start, fdd_link_ended, fdd_link_stop);
	}
	else {
		menu_usb_reader(&p, 0, usb_reader_start, usb_reader_ejected, usb_reader_stop);
	}
}

/* the real drives out of FDD1 / FDD2 for the link (the PC may change their disks): the machine starts without them.
 * From the saved settings: the machine has already let its drives go (fdd_phys.c clears the names when ejected). */
static void drop_real_drives(void)
{
	int i, changed = 0;

	for (i = 0; i < 2; i++) {
		const char *key = i ? "fdd1" : "fdd0";

		if (fdd_phys_is(settings_get(key, ""))) {
			g_settings.fdd_image[i][0] = '\0';
			settings_set(key, "");
			changed = 1;
		}
	}
	if (changed) {
		settings_save();
	}
}

/* the FDD Link's serial port, once the drives have been looked for (that takes a moment: not on the way to the
 * machine) */
static void *link_listen(void *arg)
{
	(void)arg;
	fdd_phys_wait_probe();
	while (fdd_phys_init(0) && !fdd_phys_count()) {	/* the drives powered later: found by the drive thread */
		pal_sleep_us(1000000);
	}
	fdd_link_listen();
	return NULL;
}

static void *emulate(void *arg)
{
	UINT16 *fb = pal_video_frame();
	UINT32 hz, prevcyc = cycles_now();
	UINT64 t0 = pal_now_us();		/* real time at the base */
	SINT64 emu_us = 0;			/* emulated time since the base */
	int total = 0, since_render = 0;

	(void)arg;
	g_comp_async = post_composite;
	lamps_settle();
	while (!s_quit) {
		UINT nkey, dcomp;
		UINT32 cyc, dcyc;
		SINT64 debt;
		int down, render, gap;

		if (pal_input_menu_request()) {
			int r = run_menu();

			if (r == MENU_FDD_LINK && fdd_link_sd_asked()) {
				r = MENU_USB_SD;		/* the PC asked for the card */
			}
			if (r == MENU_RESET || r == MENU_POWEROFF || r == MENU_USB_SD || r == MENU_USB_IMAGE || r == MENU_FDD_LINK) {
				s_end = r;
				break;
			}
			fdd_phys_menu_opened();		/* a real drive may hold another disk now */
			apply_mouse_speed();
			/* time stood still while the window was open: start counting again from here */
			t0 = pal_now_us();
			emu_us = 0;
			prevcyc = cycles_now();
		}
		if (fdd_link_sd_asked()) {		/* the PC's emulator asked for the card: SD Card Reader Mode */
			s_end = MENU_USB_SD;
			break;
		}
		if (fdd_link_asked()) {			/* the PC's emulator wants the drives: the link, no window needed */
			s_end = MENU_FDD_LINK;
			break;
		}
		fdd_ext_tick();
		fdd_phys_tick();
		lamps_tick();
		if (fdd_phys_stalled()) {		/* a real drive coming up: the machine waits for it (fdd_phys.c) */
			pal_sleep_us(2000);
			t0 = pal_now_us();
			emu_us = 0;
			prevcyc = cycles_now();
			continue;
		}
		while (pal_input_pop(&nkey, &down)) {
			keyunit_key(nkey, down);
		}
		hz = g_mach.cpu_clock ? g_mach.cpu_clock : 9984000;

		/* a frame is rendered when the present thread has finished the one before; a machine that has fallen behind
		 * real time renders fewer (every 3rd from 20 ms, every 6th from 35 ms) and none past 50 ms, so that the
		 * sound, which is tied to the emulated time, keeps being fed */
		debt = emu_us - (SINT64)(pal_now_us() - t0);		/* < 0: behind */
		since_render++;
		gap = (debt < -35000) ? 6 : (debt < -20000) ? 3 : 1;
		render = g_pc98_draw_enabled && since_render >= gap && !pal_video_busy() && debt > -50000;
		if (render) {
			since_render = 0;
		}
		dcomp = g_frames_composed;
		machine_frame(render ? TRUE : FALSE);
		if (render) {
			if (g_frames_composed != dcomp) {
				if (!pal_video_take_job()) {
					pal_video_present((int)g_geom.lines);
				}
			}
			else if (g_frames_composed == 0 && (total % 8) == 0) {
				boot_text(fb);
				pal_video_present(400);
			}
		}
		total++;

		/* emulated clocks this frame; the sound owed and the real-time wait both follow from them */
		cyc = cycles_now();
		dcyc = cyc - prevcyc;
		prevcyc = cyc;
		if (dcyc == 0 || dcyc > hz / 20) {
			dcyc = hz / 60;
		}
		if (snd_is_async()) {
			__atomic_add_fetch(&s_snd_owed, (SINT32)((SINT64)dcyc * FM_RATE / hz), __ATOMIC_ACQ_REL);
			snd_wake();
		}
		emu_us += (SINT64)dcyc * 1000000 / hz;
		if (!s_flat_out) {
			const SINT64 now = (SINT64)(pal_now_us() - t0), ahead = emu_us - now;

			if (ahead > 200) {
				pal_sleep_us((UINT64)ahead);		/* ahead of real time: wait it out */
			}
			else if (ahead < -200000) {
				emu_us = now;				/* more than 200 ms behind: let it go */
			}
		}
	}
	s_quit = 1;
	return NULL;
}

static void on_signal(int sig)
{
	(void)sig;
	s_quit = 1;
}

static int usage(void)
{
	fputs("98pi_zero2w [--root DIR] [--hdd NAME] [--fd0 NAME] [--fd1 NAME] [--cd NAME] [--bios NAME] [--font NAME]\n"
	      "      [--mul N] [--cpu 0|1|2] [--scale 0|1] [--flat 1]\n", stderr);
	return 2;
}

int main(int argc, char **argv)
{
	const char *root = "/sd/98Pi_Zero2W", *hdd = NULL, *fd[2] = { NULL, NULL }, *cd = NULL, *bios = NULL, *font = NULL;
	int mul = 0, cpu = -1, scale = -1, i;
	pthread_t emu;
	struct sigaction sa;
	struct stat st;

	/* the log is a file (the start-up script's 2> /tmp/98pi_zero2w.log): started afresh, also after a reset, which runs the
	 * program again on the same open file */
	if (fstat(2, &st) == 0 && S_ISREG(st.st_mode) && lseek(2, 0, SEEK_SET) == 0 && ftruncate(2, 0)) {
	}

	for (i = 1; i < argc; i++) {
		const char *a = argv[i], *v = (i + 1 < argc) ? argv[i + 1] : NULL;

		if (v == NULL) return usage();
		if (!strcmp(a, "--root")) root = v;
		else if (!strcmp(a, "--hdd")) hdd = v;
		else if (!strcmp(a, "--fd0")) fd[0] = v;
		else if (!strcmp(a, "--fd1")) fd[1] = v;
		else if (!strcmp(a, "--cd")) cd = v;
		else if (!strcmp(a, "--bios")) bios = v;
		else if (!strcmp(a, "--font")) font = v;
		else if (!strcmp(a, "--mul")) mul = atoi(v);
		else if (!strcmp(a, "--cpu")) cpu = atoi(v);
		else if (!strcmp(a, "--scale")) scale = atoi(v);
		else if (!strcmp(a, "--flat")) s_flat_out = atoi(v);
		else return usage();
		i++;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	pal_set_root(root);
	hf_init();
	s_mute = getenv("PC98_MUTE") != NULL;

	/* what the menu chose last time (98pi_zero2w.cfg); an option on the command line goes before it */
	settings_load();
	if (hdd == NULL) {
		/* nothing chosen yet: the disk a new card is expected to carry. An ejected disk is an empty name in the
		 * file, which is not "nothing chosen". */
		hdd = settings_has("hdd") ? settings_get("hdd", "") : (file_exists("/HDD.NHD") ? "/HDD.NHD" : "");
	}
	for (i = 0; i < 2; i++) {
		if (fd[i] == NULL) {
			fd[i] = settings_get(i ? "fdd1" : "fdd0", "");
		}
	}
	if (fd[0][0] && !strcmp(fd[0], fd[1])) {	/* one disk in both drives (an old settings file): FDD1 only */
		fd[1] = "";
	}
	if (cd == NULL) {
		cd = settings_get("cd", "");
	}
#ifdef PAL_LOG
	/* development: PC98_FDD_SIM=A.HDM[,B.HDM] (under the root) puts simulated drives in place of the FDD Link */
	if (getenv("PC98_FDD_SIM")) {
		char list[MAX_PATH * 2], *tok, *save = NULL;
		int n = 0;

		snprintf(list, sizeof(list), "%s", getenv("PC98_FDD_SIM"));
		for (tok = strtok_r(list, ",", &save); tok && n < 2; tok = strtok_r(NULL, ",", &save), n++) {
			char path[MAX_PATH * 2];

			snprintf(path, sizeof(path), "%s/%s", root, tok);
			fdd_hw_sim_insert(n, path, 0);
		}
		fdd_phys_init(1);
	}
	else
#endif
	fdd_phys_init(0);				/* the FDD Link, if it is on the header */
	snprintf(g_bios_file, sizeof(g_bios_file), "%s", bios ? bios : settings_get("biosfile", ""));
	snprintf(g_font_file, sizeof(g_font_file), "%s", font ? font : settings_get("fontfile", ""));
	if (mul <= 0) {
		mul = settings_get_int("multiple", 3, 1, CPU_MULT_LIMIT);
	}
	if (cpu < 0) {
		cpu = settings_get_int("cpumode", 2, 0, 2);
	}
	pal_video_set_scale((scale >= 0) ? scale : settings_get_int("scaler", 0, 0, 1));
	{
		char bank[MAX_PATH * 2];

		snprintf(bank, sizeof(bank), "%s/SYMPHONY.BNK", root);
		symphony_open(bank, (int)pal_audio_rate());	/* the recordings of Symphony, when they are on the card */
		pal_audio_set_mix(symphony_mix);
		i = settings_get_int("soundfx", 0, 0, 5);
		audio_set_fx((i == 5 && !symphony_available()) ? 0 : i);
	}
	s_volume = settings_get_int("volume", 100, 0, 100);
	s_lamps = settings_get_int("lamps", 1, 0, 1);
	g_line200 = settings_get_int("line200", 0, 0, 2);
	g_mouse_speed = settings_get_int("mousespeed", MOUSE_SPEED_STD, 0, MOUSE_SPEED_N - 1);
	g_cpu_mode = g_cpu_mode_boot = (cpu < 0 || cpu > 2) ? 2 : cpu;

	pal_video_open(CPU_VIDEO);
	pal_input_open(CPU_HOST);
	apply_mouse_speed();
	pal_bt_auto_start();			/* no keyboard: one waiting to be paired is paired, for the first minute */

	/* the machine: a PC-9801VX with an EGC, 13 MB of extended memory, two floppy drives with the 1.44 MB interface
	 * and a PC-9801-26K sound board */
	machine_defaults();
	pcs_copy(g_settings.model, "VX", sizeof(g_settings.model));
	g_settings.gfx_chip = 3;
	g_settings.clock_mul = (UINT)((mul < 1) ? 1 : (mul > CPU_MULT_LIMIT) ? CPU_MULT_LIMIT : mul);
	g_settings.ext_mb = 13;
	/* the graphics GDC's clock: 5 MHz, as the machine's own runs (98TAB5 1.3.0). DIP switch 2-8 on (bit clear) tells
	 * the programs it runs at 5 MHz; the speeds past that are reported the same way */
	g_settings.gdc_clock = (UINT8)settings_get_int("gdcclock", GDC_CLK_5, 0, GDC_CLK_COUNT - 1);
	if (g_settings.gdc_clock != GDC_CLK_2_5) {
		g_settings.dip_switch[1] &= (UINT8)~0x80u;
	}
	g_settings.key_repeat = 1;
	g_settings.key_repeat_delay_ms = 500;
	g_settings.key_repeat_rate_ms = 60;
	g_settings.sound_board = SOUND_26K;
	g_settings.sample_rate = FM_RATE;
	g_settings.audio_block_ms = FM_BLOCK_MS;
	g_settings.volume_all = 70;
	g_settings.volume_fm = 100;
	g_settings.volume_ssg = 100;
	pcs_copy(g_settings.rom_dir, "/", sizeof(g_settings.rom_dir));
	if (g_bios_file[0] && !file_exists(g_bios_file)) {
		g_bios_file[0] = '\0';
	}
	if (g_font_file[0] && !file_exists(g_font_file)) {
		g_font_file[0] = '\0';
	}
	pcs_copy(g_settings.font_file, g_font_file[0] ? g_font_file : ":builtin/FONT.ROM", sizeof(g_settings.font_file));
	g_settings.fdd_fitted |= 0x03;
	g_settings.fdd_144 = 1;
	g_settings.base_clock = settings_get_int("clkbase8", 0, 0, 1) ? CLK_BASE8 : CLK_BASE5;
	if (hdd[0] && file_exists(hdd)) {
		pcs_copy(g_settings.hdd_image[0], hdd, sizeof(g_settings.hdd_image[0]));
	}
	if (cd[0] && file_exists(cd)) {
		pcs_copy(g_settings.cd_image, cd, sizeof(g_settings.cd_image));
	}
	if (cpu == 0) {
		g_settings.dip_switch[2] |= 0x80;
	}
	else {
		g_settings.dip_switch[2] &= (UINT8)~0x80;
	}
	g_cpu.x386.enabled = (cpu == 2);

	keyunit_init();
	machine_init();
	video_set_line200(g_line200);
	machine_reset();
	for (i = 0; i < 2; i++) {
		if (fdd_phys_is(fd[i])) {		/* a real drive: once the drives have been looked for */
			fdd_phys_wait_probe();
			fdd_phys_mount(i, fdd_phys_is(fd[i]));
		}
		else if (fd[i][0] && file_exists(fd[i]) && fdd_ext_is(fd[i])) {
			fdd_ext_mount(i, fd[i]);
		}
		else if (fd[i][0] && file_exists(fd[i]) && drv_fd_mount(i, fd[i]) == 0) {
			pcs_copy(g_settings.fdd_image[i], fd[i], sizeof(g_settings.fdd_image[i]));
		}
	}
	machine_sync_switches();
	pal_log("98pi_zero2w: root %s, hdd [%s] fd [%s] [%s] cd [%s], x%u, cpu mode %d\n", pal_root(), g_settings.hdd_image[0],
		g_settings.fdd_image[0], g_settings.fdd_image[1], g_settings.cd_image, g_settings.clock_mul, cpu);

	fdd_ext_started();
	fdd_phys_started();
	{
		pthread_t lt;

		if (pthread_create(&lt, NULL, link_listen, NULL) == 0) {
			pthread_detach(lt);
		}
	}
	sound_start();
	pal_lock_memory();
	if (pthread_create(&emu, NULL, emulate, NULL)) {
		return 1;
	}
	pal_thread_setup(emu, CPU_EMU, 20);
	pthread_join(emu, NULL);

	snd_wake();
	pthread_join(s_snd_thread, NULL);
	pal_video_wait();
	machine_term();				/* the disk images are closed: what was written is on the card */
	hf_term();
	if (s_end == MENU_USB_SD || s_end == MENU_USB_IMAGE || s_end == MENU_FDD_LINK) {	/* the card, an image or the drives to the PC, then the machine again */
		symphony_close();			/* its recordings are a file on the card, open: the card could not be let go */
		if (s_end == MENU_FDD_LINK) {
			drop_real_drives();
		}
		run_reader();
		if (s_end == MENU_FDD_LINK && fdd_link_sd_asked()) {	/* the link ended into SD Card Reader Mode */
			s_end = MENU_USB_SD;
			run_reader();
		}
		s_end = MENU_RESET;
	}
	fdd_phys_stop();				/* every write on its disk before the program goes */
	pal_bt_auto_stop();				/* nothing of it left running when the program runs again */
	pal_input_close();
	pal_video_close();
	pal_audio_close();
	if (s_end == MENU_RESET) {			/* the machine again, from the settings just saved */
		char self[MAX_PATH];
		const ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);

		if (n > 0) {				/* by its own name, so that it is still found under that name */
			self[n] = '\0';
			execv(self, argv);
		}
	}
	else if (s_end == MENU_POWEROFF) {
		sync();
		if (system("poweroff")) {
		}
	}
	return 0;
}
