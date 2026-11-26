/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * uipreview.c - the settings window (app/ui/menu.c) drawn on a PC into PNG files, driven by a script instead of a
 * mouse and a keyboard: a look at the window without the board.
 *
 *   uipreview ROOT WIDTH HEIGHT BACKGROUND.ppm step...
 *     m:X,Y   move the pointer        c       click (press, then release)
 *     d / u   button down / up        w:N     wheel
 *     k:HH    press and release key HH (PC-98 key number, hex)
 *     s:NAME  write NAME.png          (the script's end closes the window)
 */
#include <compiler.h>
#include <pc98.h>
#include <host.h>
#include <stdio.h>
#include "pal.h"
#include "audio_fx.h"
#include "menu.h"

#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb_image_write.h"
#pragma GCC diagnostic pop

int g_cpu_mode = 2, g_cpu_mode_boot = 2, g_line200 = 0, g_mouse_speed = MOUSE_SPEED_STD;
char g_bios_file[40] = "", g_font_file[40] = "";

static UINT16 s_frame[640 * 480];
UINT16 *host_frame(int *w, int *h, int *stride) { *w = 640; *h = 480; *stride = 1280; return s_frame; }
UINT8 host_mouse(SINT16 *dx, SINT16 *dy) { *dx = *dy = 0; return 0xa0; }
UINT8 host_joypad(void) { return 0xff; }
void host_fdd_access(UINT8 d) { (void)d; }
void host_hdd_access(UINT8 d) { (void)d; }
void host_cd_access(void) {}
int symphony_available(void) { return 0; }	/* the preview has no recordings: the window as without them */

static int s_w, s_h, s_argc, s_at, s_mx, s_my, s_btn, s_release;
static char **s_argv;
static UINT32 *s_px;
static UINT8 *s_bg;			/* RGB, the screen's size: what the machine's plane shows */
static int s_volume = 70, s_scale, s_lamps = 1;

static UINT32 *begin(void) { return s_px; }
static void end(void) {}

static void save(const char *name)
{
	UINT8 *out = (UINT8 *)malloc((size_t)s_w * s_h * 3);
	char file[256];
	int i, c;

	for (i = 0; i < s_w * s_h; i++) {		/* the window's plane over the machine's */
		const UINT32 p = s_px[i];
		const unsigned ia = 255 - (p >> 24);

		for (c = 0; c < 3; c++) {
			const unsigned v = ((p >> (16 - 8 * c)) & 255) + (s_bg[3 * i + c] * ia + 127) / 255;

			out[3 * i + c] = (UINT8)((v > 255) ? 255 : v);
		}
	}
	/* the pointer */
	for (i = 0; i < 18; i++) {
		for (c = 0; c <= i * 2 / 3 && c < 12; c++) {
			const int x = s_mx + c, y = s_my + i;

			if (x < s_w && y < s_h) {
				const int edge = (c == 0 || c == i * 2 / 3 || i == 17);

				out[3 * (y * s_w + x)] = out[3 * (y * s_w + x) + 1] = out[3 * (y * s_w + x) + 2] = edge ? 0 : 255;
			}
		}
	}
	snprintf(file, sizeof(file), "%s.png", name);
	stbi_write_png(file, s_w, s_h, 3, out, s_w * 3);
	free(out);
}

static void poll_fn(MenuInput *in, int wait_ms)
{
	(void)wait_ms;
	if (s_release) {				/* the second half of a click or a key */
		if (s_release == 1) {
			s_btn = 0;
		}
		else {
			in->keys[0].code = (UINT8)(s_release - 2);
			in->keys[0].down = 0;
			in->nkeys = 1;
		}
		s_release = 0;
	}
	else if (s_at < s_argc) {
		const char *a = s_argv[s_at++];

		if (a[0] == 'm') sscanf(a + 2, "%d,%d", &s_mx, &s_my);
		else if (a[0] == 'c') { s_btn = 1; s_release = 1; }
		else if (a[0] == 'd') s_btn = 1;
		else if (a[0] == 'u') s_btn = 0;
		else if (a[0] == 'w') in->wheel = atoi(a + 2);
		else if (a[0] == 'k') {
			in->keys[0].code = (UINT8)strtoul(a + 2, NULL, 16);
			in->keys[0].down = 1;
			in->nkeys = 1;
			s_release = 2 + in->keys[0].code;
		}
		else if (a[0] == 's') save(a + 2);
	}
	else {
		exit(0);
	}
	in->mouse_x = s_mx;
	in->mouse_y = s_my;
	in->buttons = s_btn;
}

static const UINT16 *picture(int *w, int *h) { *w = 640; *h = 400; return s_frame; }
static int volume(void) { return s_volume; }
static void set_volume(int v) { s_volume = v; }
static int scale(void) { return s_scale; }
static void set_scale(int m) { s_scale = m; }
static int lamps(void) { return s_lamps; }
static void set_lamps(int on) { s_lamps = on; }
static void set_speed(UINT m) { (void)m; }

static int bt_list(BtDevice *out, int max, int scan)
{
	static const BtDevice known[3] = {
		{ "F7:B2:15:6B:1C:00", "BT5 Keyboard", 1, 1 }, { "C2:F8:BA:3C:03:C5", "Bluetooth Mouse M240", 1, 0 },
		{ "3C:84:27:B0:00:02", "8BitDo Zero 2 gamepad", 0, 0 },
	};
	int i, n = 0;

	for (i = 0; i < 3 && n < max; i++) {
		if (scan ? !known[i].paired : known[i].paired) {
			out[n++] = known[i];
		}
	}
	return n;
}
static int bt_pair(const char *addr) { (void)addr; return 0; }
static void bt_remove(const char *addr) { (void)addr; }

int main(int argc, char **argv)
{
	MenuPlatform p;
	FILE *f;
	int bw, bh, maxv, x, y, dw, dh, ox, oy;
	UINT8 *src;

	if (argc < 5) {
		return 2;
	}
	pal_set_root(argv[1]);
	s_w = atoi(argv[2]);
	s_h = atoi(argv[3]);
	s_px = (UINT32 *)calloc((size_t)s_w * s_h, 4);
	s_bg = (UINT8 *)calloc((size_t)s_w * s_h, 3);
	f = fopen(argv[4], "rb");
	if (f && fscanf(f, "P6 %d %d %d", &bw, &bh, &maxv) == 3) {
		fgetc(f);
		src = (UINT8 *)malloc((size_t)bw * bh * 3);
		if (fread(src, 3, (size_t)bw * bh, f) == (size_t)bw * bh) {
			bh = 400;				/* the machine's 400 lines, as large as fits */
			dh = s_h;
			dw = s_h * bw / bh;
			if (dw > s_w) { dw = s_w; dh = s_w * bh / bw; }
			ox = (s_w - dw) / 2;
			oy = (s_h - dh) / 2;
			for (y = 0; y < dh; y++) {
				for (x = 0; x < dw; x++) {
					memcpy(s_bg + 3 * ((size_t)(oy + y) * s_w + ox + x), src + 3 * ((size_t)(y * bh / dh) * bw + x * bw / dw), 3);
				}
			}
			for (y = 0; y < 400; y++) {
				for (x = 0; x < 640; x++) {
					const UINT8 *q = src + 3 * ((size_t)y * bw + x);

					s_frame[y * 640 + x] = (UINT16)(((q[0] >> 3) << 11) | ((q[1] >> 2) << 5) | (q[2] >> 3));
				}
			}
		}
		fclose(f);
	}
	s_argc = argc;
	s_argv = argv;
	s_at = 5;
	s_mx = s_w / 2;
	s_my = s_h / 2;

	machine_defaults();
	g_settings.clock_mul = 3;
	g_mach.base_clock = g_settings.base_clock;
	snprintf(g_settings.fdd_image[0], sizeof(g_settings.fdd_image[0]), "/FD98.HDM");
	snprintf(g_settings.hdd_image[0], sizeof(g_settings.hdd_image[0]), "/FDHDD.NHD");

	memset(&p, 0, sizeof(p));
	p.width = s_w;
	p.height = s_h;
	p.begin = begin;
	p.end = end;
	p.poll = poll_fn;
	p.picture = picture;
	p.volume = volume;
	p.set_volume = set_volume;
	p.scale = scale;
	p.set_scale = set_scale;
	p.lamps = lamps;
	p.set_lamps = set_lamps;
	p.set_speed = set_speed;
	p.bt_list = bt_list;
	p.bt_pair = bt_pair;
	p.bt_remove = bt_remove;
	menu_run(&p);
	return 0;
}
