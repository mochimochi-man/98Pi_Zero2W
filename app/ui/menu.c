/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * menu.c - the settings window (menu.h).
 *
 * A window in the middle of the screen over the dimmed picture of the machine: pages down the left, the page's
 * settings on the right, the actions that end the session along the bottom. Everything can be reached with the
 * mouse (click, drag, wheel) and with the keyboard (Tab / arrows move, Left / Right change, Enter does, Esc goes
 * back). The window is redrawn whole whenever something happened; nothing is kept between frames but the state
 * below ("immediate mode"), so what is on the screen is always what the settings are. */
#include <compiler.h>
#include <pc98.h>
#include <hostfile.h>
#include <video.h>
#include <state.h>
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "media/drives.h"
#include "dev/atapi.h"
#include "util/pcstr.h"
#include "pal.h"
#include "../audio_fx.h"
#include "../symphony/symphony.h"
#include "../settings.h"
#include "../fdd_ext.h"
#include "../fdd/fdd_phys.h"
#include "../fdd/fdd_drive.h"
#include "../fdd/fdd_image.h"
#include "gfx.h"
#include "menu.h"

#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb_image_write.h"
#pragma GCC diagnostic pop

#ifndef PC98PI_ZERO2W_VERSION
#define PC98PI_ZERO2W_VERSION "0.0.0"
#endif

/* ---- the look ---- */
#define C_DIM_BG	0xb4000000u	/* over the machine's picture */
#define C_WIN		0xff14171cu
#define C_SIDE		0xff101317u
#define C_EDGE		0xff2b303au
#define C_GROUP		0xff1b1f26u
#define C_LINE		0xff272c35u
#define C_TEXT		0xffe6e8ebu
#define C_DIM		0xff8a919bu
#define C_CAP		0xff6b7280u
#define C_ACCENT	0xff4c8dffu
#define C_ACCENT_HI	0xff6aa0ffu
#define C_SEL		0xff243651u
#define C_SELTEXT	0xffb4ccffu
#define C_CTRL		0xff2a2f38u
#define C_CTRL_HI	0xff363c48u
#define C_DANGER	0xffe5534bu
#define C_SHADOW	0x50000000u

/* sizes at a screen 1080 lines high; P() scales them to the screen */
#define WIN_W		1240
#define WIN_H		780
#define TITLE_H		60
#define SIDE_W		232
#define FOOT_H		76
#define PAD		28
#define ROW_H		60
#define BTN_H		40
#define F_BODY		19
#define F_SMALL		16
#define F_TITLE		22

/* PC-98 key numbers */
enum { K_ESC = 0x00, K_BS = 0x0e, K_TAB = 0x0f, K_RET = 0x1c, K_SPACE = 0x34, K_PGUP = 0x36, K_PGDN = 0x37,
       K_UP = 0x3a, K_LEFT = 0x3b, K_RIGHT = 0x3c, K_DOWN = 0x3d, K_KP8 = 0x43, K_KP4 = 0x46, K_KP6 = 0x48,
       K_KP2 = 0x4b, K_SHIFT = 0x70 };

#define MAX_LAYERS	4
#define REPEAT_DELAY_US	400000
#define REPEAT_EVERY_US	50000

typedef int (*LayerFn)(void *ctx);		/* draws the layer; nonzero ends it with that result */

#define MAX_WIDGETS	96

typedef struct {
	LayerFn	fn;
	void	*ctx;
	int	focus, count;			/* the widget with the keyboard; widgets handed out this frame */
	short	rect[MAX_WIDGETS][4];		/* where each widget was drawn this frame (x, y, w, h): the arrow keys go by it */
	int	col_x;				/* up and down in a row of presses keep to this column (0: from the focused widget) */
	int	side;				/* the first `side` widgets are a side list: up and down stay in it or out of it */
	int	home;				/* the side item for the page shown (-1: none): where the focus enters the side */
	int	foot;				/* the first of the buttons along the bottom (-1: none): where down enters them */
} Layer;

static struct {
	const MenuPlatform *p;
	Surface	s;
	float	k;				/* screen height / 1080 */
	int	mx, my, down, pressed, released, wheel;
	int	key;				/* the key pressed this frame, -1 none */
	int	shift;
	int	kbd;				/* the keyboard was used last: the focus is shown */
	int	input;				/* the layer being drawn takes input */
	Layer	layer[MAX_LAYERS];
	int	depth, cur;
	int	press_id, drag_id;		/* layer << 16 | widget */
	int	held;				/* the arrow being held (-1 none) */
	UINT64	held_next;
	UINT8	queue[MENU_KEYS];		/* key presses not handled yet */
	int	nqueue;
	int	dirty;				/* draw another frame even without input */
	int	act, act_arg;			/* what a button asked for: done after the frame, not in the middle of drawing it */
	int	first_focus;			/* the widget the next layer opens with */
	int	quit;				/* the program is being stopped: every loop ends */
	int	link;				/* quit for the FDD Link (the PC asked for the drives) */
	int	in_menu;			/* menu_run(): the settings window, not a reader's screen */
	int	wx, wy;				/* the window's corner */
	int	(*watch)(void);			/* checked while nothing is drawn: nonzero draws a frame (something changed) */
} U;

enum { A_NONE, A_CHOOSE_IMAGE, A_EJECT, A_NEW_DISK, A_CHOOSE_ROM, A_SCREENSHOT, A_STATE, A_BT_ADD, A_BT_REMOVE, A_RESET, A_POWEROFF,
       A_USB_SD, A_USB_IMAGE, A_FDD_LINK, A_FDD_IMAGE };

int g_menu_usb_drive = 2;
static int drive_pick_layer(void *ctx);

static void post(int act, int arg)
{
	U.act = act;
	U.act_arg = arg;
	U.dirty = 1;
}

/* the window size the user chose (Display page): 0 standard, 1 large, 2 largest; kept as "uisize" */
static int s_ui_size;
/* the window's language (Display page): 0 English, 1 Japanese; kept as "lang" */
static int s_lang;
#define TR(en, ja)	(s_lang ? (ja) : (en))
static int s_gdc_boot = -1;		/* the GDC clock the machine was started with (the DIP switch it reads) */

/* the scale of every size in this file: the screen against 1920 x 1080, times the chosen size, as far as the
 * window still fits on the screen */
static void ui_scale(void)
{
	static const float grow[3] = { 1.0f, 1.15f, 1.3f };
	float k = (float)U.p->height / 1080.0f, fit;

	if ((float)U.p->width / 1920.0f < k) {
		k = (float)U.p->width / 1920.0f;
	}
	k *= grow[s_ui_size];
	fit = (float)(U.p->width - 32) / (float)WIN_W;
	if ((float)(U.p->height - 32) / (float)WIN_H < fit) {
		fit = (float)(U.p->height - 32) / (float)WIN_H;
	}
	U.k = (k < fit) ? k : fit;
}

static int P(int n)
{
	return (int)((float)n * U.k + 0.5f);
}

/* ---- widgets ---- */
static int inside(int x, int y, int w, int h)
{
	return U.mx >= x && U.mx < x + w && U.my >= y && U.my < y + h;
}

static int is_up(int k) { return k == K_UP || k == K_KP8; }
static int is_down(int k) { return k == K_DOWN || k == K_KP2; }
static int is_left(int k) { return k == K_LEFT || k == K_KP4; }
static int is_right(int k) { return k == K_RIGHT || k == K_KP6; }

/* a widget that can hold the keyboard. Returns its number; *focused, *hot (pointer over it) are for drawing */
static int widget(int x, int y, int w, int h, int *focused, int *hot)
{
	Layer *l = &U.layer[U.cur];
	const int id = l->count++, gid = (U.cur << 16) | id;

	if (id < MAX_WIDGETS) {
		l->rect[id][0] = (short)x;
		l->rect[id][1] = (short)y;
		l->rect[id][2] = (short)w;
		l->rect[id][3] = (short)h;
	}
	*hot = U.input && inside(x, y, w, h);
	if (*hot && U.pressed) {
		l->focus = id;
		l->col_x = 0;
		U.press_id = gid;
		U.kbd = 0;
	}
	*focused = U.input && l->focus == id;
	return gid;
}

static int clicked(int gid, int hot)
{
	return hot && U.released && U.press_id == gid;
}

static void focus_ring(int x, int y, int w, int h, int r, int focused)
{
	if (focused && U.kbd) {
		gfx_frame(&U.s, x - P(3), y - P(3), w + P(6), h + P(6), r + P(3), P(2), C_ACCENT);
	}
}

static void text_centered(int x, int y, int w, int h, const char *t, int size, int font, UINT32 c)
{
	const int tw = gfx_text_width(t, size, font);

	gfx_text(&U.s, x + (w - tw) / 2, y + (h - gfx_line_height(size)) / 2, t, size, font, c, 0);
}

enum { B_PLAIN, B_PRIMARY, B_DANGER, B_OFF };

static int button(int x, int y, int w, int h, const char *label, int style)
{
	int focused, hot, gid, go;

	gid = widget(x, y, w, h, &focused, &hot);
	if (style == B_OFF) {			/* it takes the keyboard (so the arrows keep to the rows as drawn), not a press */
		gfx_round(&U.s, x, y, w, h, P(8), C_GROUP);
		gfx_frame(&U.s, x, y, w, h, P(8), 1, C_LINE);
		text_centered(x, y, w, h, label, P(F_SMALL), FONT_MEDIUM, C_CAP);
		focus_ring(x, y, w, h, P(8), focused);
		return 0;
	}
	go = clicked(gid, hot) || (focused && (U.key == K_RET || U.key == K_SPACE));
	gfx_round(&U.s, x, y, w, h, P(8),
		  (style == B_PRIMARY) ? (hot ? C_ACCENT_HI : C_ACCENT) : (hot ? C_CTRL_HI : C_CTRL));
	text_centered(x, y, w, h, label, P(F_SMALL), FONT_MEDIUM,
		      (style == B_PRIMARY) ? 0xffffffffu : (style == B_DANGER) ? C_DANGER : C_TEXT);
	focus_ring(x, y, w, h, P(8), focused);
	if (go) {
		U.key = -1;
		U.dirty = 1;
	}
	return go;
}

/* Enter or Space on a choice made with left and right: the focus back to the side list, if the layer has one */
static int to_home(void)
{
	Layer *l = &U.layer[U.cur];

	if (l->home < 0) {
		return 0;
	}
	l->focus = l->home;
	l->col_x = 0;
	U.dirty = 1;
	return 1;
}

/* one of a few choices side by side. Returns the choice (cur when nothing happened) */
static int segment(int x, int y, int w, int h, const char *const *opt, int n, int cur)
{
	const int sw = w / n;
	int focused, hot, gid, i, now = cur;

	gid = widget(x, y, w, h, &focused, &hot);
	gfx_round(&U.s, x, y, w, h, P(8), C_CTRL);
	for (i = 0; i < n; i++) {
		const int sx = x + i * sw, over = hot && inside(sx, y, sw, h);

		if (i == cur) {
			gfx_round(&U.s, sx + P(3), y + P(3), sw - P(6), h - P(6), P(6), C_ACCENT);
		}
		else if (over) {
			gfx_round(&U.s, sx + P(3), y + P(3), sw - P(6), h - P(6), P(6), C_CTRL_HI);
		}
		text_centered(sx, y, sw, h, opt[i], P(F_SMALL), FONT_MEDIUM, (i == cur) ? 0xffffffffu : C_DIM);
		if (over && clicked(gid, hot)) {
			now = i;
		}
	}
	if (focused) {
		if (is_left(U.key) && cur > 0) now = cur - 1;
		if (is_right(U.key) && cur < n - 1) now = cur + 1;
		if (U.key == K_RET || U.key == K_SPACE) {
			if (!to_home()) now = (cur + 1) % n;		/* in a window with a side list: done, back to it */
		}
		/* at an end the arrow is left for the next widget that way */
		if (now != cur || U.key == K_RET || U.key == K_SPACE) U.key = -1;
	}
	focus_ring(x, y, w, h, P(8), focused);
	if (now != cur) {
		U.dirty = 1;
	}
	return now;
}

/* a value from 0 to steps - 1 on a track. Returns the value */
static int slider(int x, int y, int w, int h, int cur, int steps)
{
	const int r = P(9), tx0 = x + r, tx1 = x + w - r, cy = y + h / 2;
	int focused, hot, gid, now = cur, kx;

	gid = widget(x, y, w, h, &focused, &hot);
	if (hot && U.pressed) {
		U.drag_id = gid;
	}
	if (U.drag_id == gid && U.down) {
		const int pos = (U.mx < tx0) ? 0 : (U.mx > tx1) ? tx1 - tx0 : U.mx - tx0;

		now = (pos * (steps - 1) + (tx1 - tx0) / 2) / (tx1 - tx0);
	}
	if (focused) {
		if (is_left(U.key) && cur > 0) now = cur - 1;
		if (is_right(U.key) && cur < steps - 1) now = cur + 1;
		if (now != cur) U.key = -1;			/* at an end the arrow is left for the next widget that way */
		if ((U.key == K_RET || U.key == K_SPACE) && to_home()) U.key = -1;
	}
	kx = tx0 + (tx1 - tx0) * now / (steps - 1);
	gfx_round(&U.s, tx0, cy - P(3), tx1 - tx0, P(6), P(3), C_CTRL);
	gfx_round(&U.s, tx0, cy - P(3), kx - tx0, P(6), P(3), C_ACCENT);
	gfx_disc(&U.s, (float)kx, (float)cy, (float)r, (hot || U.drag_id == gid) ? 0xffffffffu : C_TEXT);
	focus_ring(x, y, w, h, P(8), focused);
	if (now != cur) {
		U.dirty = 1;
	}
	return now;
}

static int toggle(int x, int y, int on)
{
	const int w = P(52), h = P(30);
	int focused, hot, gid, now = on;

	gid = widget(x, y, w, h, &focused, &hot);
	if (clicked(gid, hot) || (focused && (U.key == K_RET || U.key == K_SPACE || (is_left(U.key) && on) || (is_right(U.key) && !on)))) {
		now = !on;
		U.key = -1;
		U.dirty = 1;
	}
	gfx_round(&U.s, x, y, w, h, h / 2, now ? C_ACCENT : C_CTRL);
	gfx_disc(&U.s, (float)(now ? x + w - h / 2 : x + h / 2), (float)(y + h / 2), (float)(h / 2 - P(4)), 0xffffffffu);
	focus_ring(x, y, w, h, h / 2, focused);
	return now;
}

/* ---- rows in a group ---- */
static int s_gx, s_gw, s_gy, s_grow;	/* the group being filled */

static void group_begin(int x, int y, int w, int rows)
{
	gfx_round(&U.s, x, y, w, P(ROW_H) * rows, P(10), C_GROUP);
	s_gx = x;
	s_gw = w;
	s_gy = y;
	s_grow = 0;
}

/* the next row: its label on the left (and a note after it); returns the row's top */
static int row(const char *label, const char *note)
{
	const int y = s_gy + s_grow * P(ROW_H);
	int x;

	if (s_grow) {
		gfx_fill(&U.s, s_gx + P(20), y, s_gw - P(20), 1, C_LINE);
	}
	x = gfx_text(&U.s, s_gx + P(20), y + (P(ROW_H) - gfx_line_height(P(F_BODY))) / 2, label, P(F_BODY), FONT_REGULAR, C_TEXT, 0);
	if (note && note[0]) {
		gfx_text(&U.s, x + P(12), y + (P(ROW_H) - gfx_line_height(P(F_SMALL))) / 2, note, P(F_SMALL), FONT_REGULAR, C_ACCENT, 0);
	}
	s_grow++;
	return y;
}

/* a value on the right of a row, ending at x1 */
static void row_value(int y, int x0, int x1, const char *v, UINT32 c)
{
	const int room = x1 - x0, tw = gfx_text_width(v, P(F_BODY), FONT_REGULAR);

	if (room < P(40)) {
		return;
	}
	gfx_text(&U.s, (tw > room) ? x0 : x1 - tw, y + (P(ROW_H) - gfx_line_height(P(F_BODY))) / 2, v, P(F_BODY), FONT_REGULAR, c, room);
}

static void heading(int x, int y, const char *t)
{
	gfx_text(&U.s, x, y, t, P(F_SMALL), FONT_MEDIUM, C_CAP, 0);
}

/* ---- frames and layers ---- */
static void take_input(void)
{
	MenuInput in;
	const int was_down = U.down;
	int i;

	U.key = -1;
	U.wheel = 0;
	if (U.nqueue == 0) {
		memset(&in, 0, sizeof(in));
		U.p->poll(&in, U.dirty ? 0 : 30);
		if (in.quit) {
			U.quit = 1;
		}
		/* the PC's emulator wants the real drives: the settings window gives way, as the running machine does
		 * (not while an image is being made of a drive: the request waits for it) */
		if (in.link && U.in_menu && !U.watch) {
			U.quit = 1;
			U.link = 1;
		}
		if (in.mouse_x != U.mx || in.mouse_y != U.my) {
			U.mx = in.mouse_x;
			U.my = in.mouse_y;
			U.dirty = 1;
		}
		U.down = in.buttons & 1;
		U.wheel = in.wheel;
		for (i = 0; i < in.nkeys; i++) {
			const int k = in.keys[i].code;

			if (k == K_SHIFT) {
				U.shift = in.keys[i].down;
			}
			else if (in.keys[i].down) {
				if (U.nqueue < MENU_KEYS) {
					U.queue[U.nqueue++] = (UINT8)k;
				}
				U.held = (is_up(k) || is_down(k) || is_left(k) || is_right(k)) ? k : -1;
				U.held_next = pal_now_us() + REPEAT_DELAY_US;
			}
			else if (k == U.held) {
				U.held = -1;
			}
		}
		if (U.nqueue == 0 && U.held >= 0 && pal_now_us() >= U.held_next) {
			U.queue[U.nqueue++] = (UINT8)U.held;
			U.held_next = pal_now_us() + REPEAT_EVERY_US;
		}
	}
	if (U.nqueue) {
		U.key = U.queue[0];
		memmove(U.queue, U.queue + 1, (size_t)--U.nqueue);
		U.kbd = 1;
		U.dirty = 1;
	}
	U.pressed = U.down && !was_down;
	U.released = !U.down && was_down;
	if (U.pressed || U.released || U.down || U.wheel) {
		U.dirty = 1;
	}
	if (U.pressed) {
		U.press_id = -1;
	}
}

/* the widget nearest to the focused one in the direction (dx, dy), or -1: one in line with it (overlapping its row,
 * or its column) if there is any, else the nearest, its distance across the direction counted three times */
static int nearest(const Layer *l, int dx, int dy)
{
	const int n = (l->count < MAX_WIDGETS) ? l->count : MAX_WIDGETS, f = l->focus;
	const short *c = l->rect[f];
	const int cx = (l->col_x > 0) ? l->col_x : c[0] + c[2] / 2;		/* the column up and down keep to */
	int i, best = -1;
	long best_cost = 0;

	if (f < 0 || f >= n) {
		return -1;
	}
	if (dy) {
		/* up and down go row by row: the next row that way (the widget nearest in that direction, and those beside
		 * it), and in it the one nearest the column kept. They stay in the side list or out of it */
		int row = -1;
		long row_along = 0;

		for (i = 0; i < n; i++) {
			const short *r = l->rect[i];
			long along;

			if (i == f || (l->side && (i < l->side) != (f < l->side))) continue;
			if ((dy > 0 ? r[1] + r[3] / 2 <= c[1] + c[3] / 2 : r[1] + r[3] / 2 >= c[1] + c[3] / 2)) continue;
			along = dy > 0 ? (long)r[1] + r[3] / 2 - (c[1] + c[3] / 2) : (long)c[1] + c[3] / 2 - (r[1] + r[3] / 2);
			if (row < 0 || along < row_along) {
				row = i;
				row_along = along;
			}
		}
		if (row < 0) {
			return -1;
		}
		for (i = 0; i < n; i++) {
			const short *r = l->rect[i], *b = l->rect[row];
			long across;

			if (i == f || (l->side && (i < l->side) != (f < l->side))) continue;
			if ((dy > 0 ? r[1] + r[3] / 2 <= c[1] + c[3] / 2 : r[1] + r[3] / 2 >= c[1] + c[3] / 2)) continue;
			if (r[1] >= b[1] + b[3] || r[1] + r[3] <= b[1]) continue;	/* not beside it */
			across = (r[0] + r[2] <= cx) ? cx - (r[0] + r[2]) : (r[0] > cx) ? r[0] - cx : 0;
			if (best < 0 || across < best_cost) {
				best = i;
				best_cost = across;
			}
		}
		return best;
	}
	for (i = 0; i < n; i++) {
		const short *r = l->rect[i];
		long along, across;

		if (i == f) {
			continue;
		}
		if (dx) {
			along = dx > 0 ? (long)r[0] - (c[0] + c[2]) : (long)c[0] - (r[0] + r[2]);	/* the gap between them */
			if ((dx > 0 ? r[0] + r[2] / 2 <= c[0] + c[2] / 2 : r[0] + r[2] / 2 >= c[0] + c[2] / 2)) continue;
			across = (r[1] + r[3] <= c[1]) ? c[1] - (r[1] + r[3]) : (r[1] >= c[1] + c[3]) ? r[1] - (c[1] + c[3]) : 0;
		}
		else {
			along = dy > 0 ? (long)r[1] - (c[1] + c[3]) : (long)c[1] - (r[1] + r[3]);
			if ((dy > 0 ? r[1] + r[3] / 2 <= c[1] + c[3] / 2 : r[1] + r[3] / 2 >= c[1] + c[3] / 2)) continue;
			/* in line: the widget spans the column kept; else how far its nearer side is from it */
			across = (r[0] + r[2] <= cx) ? cx - (r[0] + r[2]) : (r[0] > cx) ? r[0] - cx : 0;
		}
		if (along < 0) {
			along = 0;
		}
		if (dx && across) {
			continue;			/* left and right stay on the same row: not a jump to another one */
		}
		{
			/* a widget in line (across 0) always goes before one that is not */
			const long cost = (across ? 1000000L : 0) + along + across * 3;

			if (best < 0 || cost < best_cost) {
				best = i;
				best_cost = cost;
			}
		}
	}
	return best;
}

/* one frame: every layer drawn, the top one with the input. Returns the top layer's result */
static int frame(void)
{
	int i, result = 0;

	take_input();
	if (!U.dirty && U.watch && U.watch()) {
		U.dirty = 1;
	}
	if (!U.dirty) {
		return 0;
	}
	U.dirty = 0;
	gfx_surface(&U.s, U.p->begin(), U.p->width, U.p->height, U.p->width);
	gfx_clear(&U.s, C_DIM_BG);
	for (i = 0; i < U.depth; i++) {
		Layer *l = &U.layer[i];
		int r;

		U.cur = i;
		U.input = (i == U.depth - 1);
		l->count = 0;
		if (i) {
			gfx_fill(&U.s, 0, 0, U.s.w, U.s.h, 0x80000000u);
		}
		r = l->fn(l->ctx);
		if (U.input) {
			result = r;
			/* a key no widget took: move the keyboard focus. Tab goes in the order the widgets were drawn; the
			 * arrows go to the nearest widget that way on the screen (the order drawn is not the order seen: a
			 * dialog draws its OK button before the Cancel to the left of it); with nothing that way the focus stays */
			if (l->count) {
				if (l->focus >= l->count) {
					l->focus = l->count - 1;
				}
				if (U.key == K_TAB) {
					const int to = U.shift ? (l->focus + l->count - 1) % l->count : (l->focus + 1) % l->count;

					if (l->home >= 0) {	/* a window with a side list: Tab goes between it and the page */
						l->focus = (l->focus < l->side && l->side < l->count) ? l->side : l->home;
					}
					else {
						l->focus = to;
					}
					l->col_x = 0;
					U.dirty = 1;
				}
				else if (is_up(U.key) || is_down(U.key) || is_left(U.key) || is_right(U.key)) {
					const int dx = is_right(U.key) ? 1 : is_left(U.key) ? -1 : 0, dy = is_down(U.key) ? 1 : is_up(U.key) ? -1 : 0;
					int to;

					if (dx || l->col_x == 0) {	/* a sideways move, or the first up / down: the column from here */
						l->col_x = 0;
					}
					to = nearest(l, dx, dy);
					if (to < 0 && dx < 0 && l->home >= 0 && l->focus >= l->side) {
						to = l->home;			/* nothing more to the left in the row: the side list */
					}
					if (to >= 0) {
						if (dy && l->col_x == 0 && l->focus < MAX_WIDGETS) {
							l->col_x = l->rect[l->focus][0] + l->rect[l->focus][2] / 2;
						}
						if (l->home >= 0 && l->focus >= l->side && to < l->side) {
							to = l->home;		/* into the side list: at the page shown */
						}
						if (dy > 0 && l->foot >= 0 && l->focus < l->foot && to >= l->foot) {
							to = l->foot;		/* down into the buttons along the bottom: always the first of them */
						}
						l->focus = to;
					}
					U.dirty = 1;
				}
			}
		}
	}
	if (U.released) {
		U.drag_id = -1;
	}
	U.p->end();
	return result;
}

/* a layer over the others until its function says it is done */
static int run_layer(LayerFn fn, void *ctx)
{
	int r = 0;

	if (U.depth >= MAX_LAYERS) {
		return 0;
	}
	U.layer[U.depth].fn = fn;
	U.layer[U.depth].ctx = ctx;
	U.layer[U.depth].focus = U.first_focus;
	U.layer[U.depth].col_x = 0;
	U.layer[U.depth].side = 0;
	U.layer[U.depth].home = -1;
	U.layer[U.depth].foot = -1;
	U.first_focus = 0;
	U.depth++;
	U.dirty = 1;
	while (r == 0 && !U.quit) {
		r = frame();
	}
	U.depth--;
	U.dirty = 1;
	return r;
}

/* the box of a dialog, centred; returns its corner in *x, *y */
static void dialog_box(int w, int h, const char *title, int *x, int *y)
{
	*x = (U.s.w - w) / 2;
	*y = (U.s.h - h) / 2;
	gfx_round(&U.s, *x - 1, *y - 1, w + 2, h + 2, P(14), C_EDGE);
	gfx_round(&U.s, *x, *y, w, h, P(13), C_WIN);
	gfx_text(&U.s, *x + P(PAD), *y + P(22), title, P(F_TITLE), FONT_MEDIUM, C_TEXT, w - 2 * P(PAD));
}

/* ---- small dialogs ---- */
typedef struct {
	const char *title, *text, *yes;
	int	danger;
} Confirm;

static int confirm_layer(void *ctx)
{
	const Confirm *c = (const Confirm *)ctx;
	const int w = P(560), h = P(220), tw = gfx_text_width(c->yes, P(F_SMALL), FONT_MEDIUM) + P(48);
	const int yw = (tw > P(150)) ? tw : P(150);	/* the word with room on both sides */
	int x, y;

	dialog_box(w, h, c->title, &x, &y);
	gfx_text(&U.s, x + P(PAD), y + P(76), c->text, P(F_BODY), FONT_REGULAR, C_DIM, w - 2 * P(PAD));
	if (button(x + w - P(PAD) - yw, y + h - P(PAD) - P(BTN_H), yw, P(BTN_H), c->yes, c->danger ? B_DANGER : B_PRIMARY)) {
		return 1;
	}
	if (button(x + w - P(PAD) - yw - P(12) - P(120), y + h - P(PAD) - P(BTN_H), P(120), P(BTN_H), TR("Cancel", "キャンセル"), B_PLAIN) || (U.input && U.key == K_ESC)) {
		return 2;
	}
	return 0;
}

static int confirm(const char *title, const char *text, const char *yes, int danger)
{
	Confirm c = { title, text, yes, danger };

	return run_layer(confirm_layer, &c) == 1;
}

/* a line of text over everything, shown at once (while something slow runs, or for a moment) */
static int notice_layer(void *ctx)
{
	const char *msg = (const char *)ctx;
	const int w = gfx_text_width(msg, P(F_BODY), FONT_REGULAR) + P(80), h = P(96);
	int x, y;

	x = (U.s.w - w) / 2;
	y = (U.s.h - h) / 2;
	gfx_round(&U.s, x - 1, y - 1, w + 2, h + 2, P(14), C_EDGE);
	gfx_round(&U.s, x, y, w, h, P(13), C_WIN);
	text_centered(x, y, w, h, msg, P(F_BODY), FONT_REGULAR, C_TEXT);
	return 0;
}

static void notice(const char *msg, int ms)
{
	const UINT64 until = pal_now_us() + (UINT64)ms * 1000;

	if (U.depth >= MAX_LAYERS) {
		return;
	}
	U.layer[U.depth].fn = notice_layer;
	U.layer[U.depth].ctx = (void *)msg;
	U.layer[U.depth].focus = 0;
	U.depth++;
	do {
		U.dirty = 1;
		frame();
	} while (pal_now_us() < until && !U.quit);
	U.depth--;
	U.dirty = 1;
}

/* ---- a list to choose from ---- */
#define LIST_MAX	512
#define LIST_NAME	256

typedef struct {
	const char *title, *empty, *ok;
	char	(*name)[LIST_NAME];	/* what is shown */
	char	(*tag)[24];		/* a note at the right of a row ("In use") */
	int	count, sel, top;
	int	extra;			/* 1: a second button (extra_label), result 3 */
	const char *extra_label;
	int	last_click;		/* the row clicked last, for the double click */
	UINT64	last_click_at;
} List;

#define LIST_ROWS	10
#define LIST_ROW_H	46

static int list_layer(void *ctx)
{
	List *l = (List *)ctx;
	const int w = P(820), h = P(76) + P(LIST_ROW_H) * LIST_ROWS + P(24) + P(BTN_H) + P(PAD);
	const int rh = P(LIST_ROW_H);
	int x, y, lx, ly, lw, i, focused, hot, gid, result = 0;

	dialog_box(w, h, l->title, &x, &y);
	lx = x + P(PAD);
	ly = y + P(76);
	lw = w - 2 * P(PAD);
	gfx_round(&U.s, lx, ly, lw, rh * LIST_ROWS, P(10), C_GROUP);
	gid = widget(lx, ly, lw, rh * LIST_ROWS, &focused, &hot);
	if (focused) {
		if (is_up(U.key) && l->sel > 0) l->sel--;
		if (is_down(U.key) && l->sel < l->count - 1) l->sel++;
		if (U.key == K_PGUP) l->sel = (l->sel > LIST_ROWS) ? l->sel - LIST_ROWS : 0;
		if (U.key == K_PGDN) l->sel = (l->sel + LIST_ROWS < l->count) ? l->sel + LIST_ROWS : l->count - 1;
		/* left and right turn the page: the rows shown move a whole page, the choice keeps its place among them */
		if (is_right(U.key) && l->count) {
			if (l->top + LIST_ROWS < l->count) {
				l->top += LIST_ROWS;
				if (l->top > l->count - LIST_ROWS) l->top = l->count - LIST_ROWS;
				l->sel = (l->sel + LIST_ROWS < l->count) ? l->sel + LIST_ROWS : l->count - 1;
			}
			else {
				l->sel = l->count - 1;
			}
			U.key = -1;
		}
		if (is_left(U.key) && l->count) {
			if (l->top > 0) {
				l->top = (l->top > LIST_ROWS) ? l->top - LIST_ROWS : 0;
				l->sel = (l->sel > LIST_ROWS) ? l->sel - LIST_ROWS : 0;
			}
			else {
				l->sel = 0;
			}
			U.key = -1;
		}
		if (is_up(U.key) || is_down(U.key) || U.key == K_PGUP || U.key == K_PGDN) {
			U.key = -1;
			if (l->sel < l->top) l->top = l->sel;
			if (l->sel >= l->top + LIST_ROWS) l->top = l->sel - LIST_ROWS + 1;
		}
		if (U.key == K_RET && l->count) {
			result = 1;
			U.key = -1;
		}
	}
	if (hot && U.wheel) {
		l->top -= U.wheel * 3;
	}
	if (l->top > l->count - LIST_ROWS) l->top = l->count - LIST_ROWS;
	if (l->top < 0) l->top = 0;
	if (l->count == 0) {
		text_centered(lx, ly, lw, rh * LIST_ROWS, l->empty, P(F_BODY), FONT_REGULAR, C_CAP);
	}
	for (i = 0; i < LIST_ROWS && l->top + i < l->count; i++) {
		const int idx = l->top + i, ry = ly + i * rh, over = hot && inside(lx, ry, lw - P(16), rh);
		int tagw = 0;

		if (idx == l->sel) {
			gfx_round(&U.s, lx + P(4), ry + P(3), lw - P(8) - P(14), rh - P(6), P(7), C_SEL);
		}
		else if (over) {
			gfx_round(&U.s, lx + P(4), ry + P(3), lw - P(8) - P(14), rh - P(6), P(7), C_CTRL);
		}
		if (l->tag && l->tag[idx][0]) {
			tagw = gfx_text_width(l->tag[idx], P(F_SMALL), FONT_MEDIUM) + P(24);
			gfx_disc(&U.s, (float)(lx + lw - P(34) - tagw + P(8)), (float)(ry + rh / 2), (float)P(4), C_ACCENT);
			gfx_text(&U.s, lx + lw - P(34) - tagw + P(20), ry + (rh - gfx_line_height(P(F_SMALL))) / 2, l->tag[idx], P(F_SMALL), FONT_MEDIUM,
				 C_ACCENT, 0);
		}
		gfx_text(&U.s, lx + P(20), ry + (rh - gfx_line_height(P(F_BODY))) / 2, l->name[idx], P(F_BODY), FONT_REGULAR,
			 (idx == l->sel) ? C_SELTEXT : C_TEXT, lw - P(70) - tagw);
		if (over && U.pressed) {
			const UINT64 now = pal_now_us();

			if (l->last_click == idx && now - l->last_click_at < 450000) {
				result = 1;			/* a double click chooses */
			}
			l->last_click = idx;
			l->last_click_at = now;
			l->sel = idx;
			U.dirty = 1;
		}
	}
	if (l->count > LIST_ROWS) {				/* where the list is */
		const int ty = ly + P(8), th = rh * LIST_ROWS - P(16);
		int kh = th * LIST_ROWS / l->count, ky;

		if (kh < P(24)) kh = P(24);
		ky = ty + (th - kh) * l->top / (l->count - LIST_ROWS);
		gfx_round(&U.s, lx + lw - P(12), ty, P(5), th, P(2), C_LINE);
		gfx_round(&U.s, lx + lw - P(12), ky, P(5), kh, P(2), C_DIM);
		if (hot && U.down && U.mx >= lx + lw - P(18)) {	/* drag along the track */
			l->top = (U.my - ty - kh / 2) * (l->count - LIST_ROWS) / ((th - kh) ? (th - kh) : 1);
			U.dirty = 1;
		}
	}
	focus_ring(lx, ly, lw, rh * LIST_ROWS, P(10), focused);
	(void)gid;
	{
		const int by = y + h - P(PAD) - P(BTN_H);
		int bx = x + w - P(PAD) - P(150);

		if (button(bx, by, P(150), P(BTN_H), l->ok, l->count ? B_PRIMARY : B_OFF)) {
			result = 1;
		}
		bx -= P(12) + P(120);
		if (button(bx, by, P(120), P(BTN_H), TR("Cancel", "キャンセル"), B_PLAIN) || (U.input && U.key == K_ESC)) {
			result = 2;
		}
		if (l->extra && button(x + P(PAD), by, P(170), P(BTN_H), l->extra_label, B_PLAIN)) {
			result = 3;
		}
	}
	return result;
}

static char s_names[LIST_MAX][LIST_NAME];
static char s_tags[LIST_MAX][24];

static int name_cmp(const void *a, const void *b)
{
	return strcasecmp((const char *)a, (const char *)b);
}

/* the files in the card's folder whose names pass the test, sorted, from s_names[first] on */
static int scan_dir(int first, int (*match)(const char *name, int arg), int arg)
{
	DIR *dir = opendir(pal_root());
	struct dirent *e;
	int n = first;

	if (dir == NULL) {
		return n;
	}
	while ((e = readdir(dir)) != NULL && n < LIST_MAX) {
		if (e->d_name[0] != '.' && strlen(e->d_name) < LIST_NAME - 1 && match(e->d_name, arg)) {
			snprintf(s_names[n++], LIST_NAME, "%s", e->d_name);
		}
	}
	closedir(dir);
	qsort(s_names + first, (size_t)(n - first), LIST_NAME, name_cmp);
	return n;
}

/* ---- disks ---- */
enum { DRV_FDD1, DRV_FDD2, DRV_HDD, DRV_CD };

static const char *drive_name(int d)
{
	static const char *const n[4] = { "FDD1", "FDD2", "HDD", "CD-ROM" };

	return n[d];
}

static char *drive_path(int d)
{
	return (d == DRV_HDD) ? g_settings.hdd_image[0] : (d == DRV_CD) ? g_settings.cd_image : g_settings.fdd_image[d];
}

/* what a drive holds, as shown: the image's name, or a real drive */
static const char *disk_label(const char *path)
{
	const int p = fdd_phys_is(path);

	if (p) {
		return (p == 1) ? TR("FDD Link 1", "FDD Link 1") : TR("FDD Link 2", "FDD Link 2");
	}
	return (path[0] == '/') ? path + 1 : path;
}

static int image_match(const char *name, int drive)
{
	static const char *const fd[] = { "nfd", "d88", "fdi", "fdd", "hdm", NULL };
	static const char *const hd[] = { "hdi", "nhd", "thd", "vhd", NULL };
	static const char *const cd[] = { "iso", "cue", NULL };
	const char *const *e = (drive == DRV_HDD) ? hd : (drive == DRV_CD) ? cd : fd;
	const char *dot = strrchr(name, '.');

	if (dot == NULL) {
		return 0;
	}
	if (drive < DRV_HDD && fdd_ext_is(name)) {
		return 1;
	}
	for (; *e; e++) {
		if (!strcasecmp(dot + 1, *e)) {
			return 1;
		}
	}
	return 0;
}

static void apply_image(int drive, const char *path)		/* path NULL: take it out */
{
	if (drive == DRV_CD) {
		/* a disc goes in or out at once when the drive is fitted; otherwise the drive comes with the next reset */
		pcs_copy(g_settings.cd_image, path ? path : "", sizeof(g_settings.cd_image));
		if (atapi_fitted()) {
			atapi_insert(path);
		}
	}
	else if (drive == DRV_HDD) {
		/* the hard disk interfaces open it at the next reset */
		pcs_copy(g_settings.hdd_image[0], path ? path : "", sizeof(g_settings.hdd_image[0]));
	}
	else if (path && fdd_phys_is(path)) {
		if (!fdd_phys_mount(drive, fdd_phys_is(path))) {
			g_settings.fdd_image[drive][0] = '\0';
		}
	}
	else if (path && fdd_ext_is(path)) {
		if (!fdd_ext_mount(drive, path)) {
			g_settings.fdd_image[drive][0] = '\0';
		}
	}
	else if (path) {
		/* out, then in a moment later, as a hand swapping disks: DOS rereads a drive it saw go not ready */
		drv_fd_swap(drive, path);
		pcs_copy(g_settings.fdd_image[drive], path, sizeof(g_settings.fdd_image[drive]));
	}
	else {
		drv_fd_swap(drive, NULL);
		g_settings.fdd_image[drive][0] = '\0';
	}
}

static void choose_image(int drive)
{
	List l;
	char title[64], path[LIST_NAME + 2];
	const char *here = drive_path(drive), *other = (drive == DRV_FDD1) ? drive_path(DRV_FDD2) : (drive == DRV_FDD2) ? drive_path(DRV_FDD1) : "";
	int i, nphys;

	memset(&l, 0, sizeof(l));
	/* the real drives of the FDD Link, when it is there, before the images */
	nphys = (drive <= DRV_FDD2) ? fdd_phys_count() : 0;
	for (i = 0; i < nphys; i++) {
		snprintf(s_names[i], LIST_NAME, "%s", disk_label(i ? FDD_PHYS_MARK "2" : FDD_PHYS_MARK "1"));
	}
	l.count = scan_dir(nphys, image_match, drive);
	for (i = 0; i < l.count; i++) {
		const int in_here = (i < nphys) ? fdd_phys_is(here) == i + 1 : here[0] && !strcmp(here + 1, s_names[i]);
		const int in_other = (i < nphys) ? fdd_phys_is(other) == i + 1 : other[0] && !strcmp(other + 1, s_names[i]);

		snprintf(s_tags[i], sizeof(s_tags[i]), "%s", in_here ? TR("In use", "使用中") : in_other ? ((drive == DRV_FDD1) ? TR("In FDD2", "FDD2で使用中") : TR("In FDD1", "FDD1で使用中")) : "");
		if (in_here) {
			l.sel = i;
		}
	}
	l.top = (l.sel >= LIST_ROWS) ? l.sel - LIST_ROWS / 2 : 0;
	snprintf(title, sizeof(title), TR("%s  \xe2\x80\x94  Choose an image", "%s  \xe2\x80\x94  イメージを選ぶ"), drive_name(drive));
	l.title = title;
	l.empty = TR("No images of this kind in the folder.", "この種類のイメージはフォルダにありません。");
	l.ok = TR("Insert", "挿入");
	l.name = s_names;
	l.tag = s_tags;
	l.last_click = -1;
	if (run_layer(list_layer, &l) == 1 && l.count) {
		if (l.sel < nphys) {
			if (fdd_phys_is(other) == l.sel + 1) {
				notice(TR("That drive is in the other FDD.", "そのドライブはもう一方のFDDで使用中です。"), 1500);
				return;
			}
			snprintf(path, sizeof(path), "%s%d", FDD_PHYS_MARK, l.sel + 1);
		}
		else {
			/* one image in both drives: two copies of a disk writing over each other (FDD Link: one real drive) */
			if (other[0] && !strcmp(other + 1, s_names[l.sel])) {
				notice(TR("That image is in the other FDD.", "そのイメージはもう一方のFDDで使用中です。"), 1500);
				return;
			}
			snprintf(path, sizeof(path), "/%s", s_names[l.sel]);
		}
		apply_image(drive, path);
	}
}

static int rom_match(const char *name, int font)
{
	const char *dot = strrchr(name, '.');

	return dot && !strcasecmp(dot, ".rom") && !strncasecmp(name, font ? "FONT" : "BIOS", 4);
}

static void choose_rom(int font)
{
	List l;
	char *dst = font ? g_font_file : g_bios_file;
	int i;

	memset(&l, 0, sizeof(l));
	snprintf(s_names[0], LIST_NAME, "%s", TR("Built-in", "内蔵"));
	l.count = scan_dir(1, rom_match, font);
	for (i = 0; i < l.count; i++) {
		const int used = (i == 0) ? !dst[0] : (dst[0] && !strcmp(dst + 1, s_names[i]));

		snprintf(s_tags[i], sizeof(s_tags[i]), "%s", used ? TR("In use", "使用中") : "");
		if (used) {
			l.sel = i;
		}
	}
	l.title = font ? TR("Font ROM  \xe2\x80\x94  applies after Reset", "フォントROM  \xe2\x80\x94  リセット後に反映") : TR("BIOS ROM  \xe2\x80\x94  applies after Reset", "BIOS ROM  \xe2\x80\x94  リセット後に反映");
	l.empty = "";
	l.ok = TR("Choose", "選択");
	l.name = s_names;
	l.tag = s_tags;
	l.last_click = -1;
	if (run_layer(list_layer, &l) == 1) {
		if (l.sel == 0) {
			dst[0] = '\0';
		}
		else {
			snprintf(dst, 40, "/%.38s", s_names[l.sel]);
		}
	}
}

/* ---- a new blank disk ---- */
typedef struct {
	int	type;			/* 0 floppy, 1..3 hard disks */
	char	name[65];
	int	len;
	int	exists;			/* Create was pressed and a file of that name is on the card */
	int	image;			/* the name of an image made from a real drive (HDM, no type to choose) */
} NewDisk;

static const int s_newdisk_mb[4] = { 0, 20, 40, 80 };

static char key_char(int k)
{
	static const char row1[] = "QWERTYUIOP", row2[] = "ASDFGHJKL", row3[] = "ZXCVBNM";

	if (k >= 0x01 && k <= 0x09) return (char)('1' + k - 1);
	if (k == 0x0a) return '0';
	if (k == 0x0b) return U.shift ? '_' : '-';
	if (k == 0x33) return '_';
	if (k >= 0x10 && k <= 0x19) return row1[k - 0x10];
	if (k >= 0x1d && k <= 0x25) return row2[k - 0x1d];
	if (k >= 0x29 && k <= 0x2f) return row3[k - 0x29];
	return 0;
}

static int newdisk_layer(void *ctx)
{
	const char *const types[4] = { TR("Floppy 1.44MB", "フロッピー 1.44MB"), "HDD 20MB", "HDD 40MB", "HDD 80MB" };
	NewDisk *n = (NewDisk *)ctx;
	const int up = n->image ? P(92) : 0, w = P(760), h = P(360) - up;
	int x, y, fx, fy, fw, focused, hot, i, result = 0;
	char shown[80];

	dialog_box(w, h, n->image ? TR("Make an HDM Image", "HDMイメージ作成") : TR("Create a new blank disk", "空のディスクを作る"), &x, &y);
	if (!n->image) {
		heading(x + P(PAD), y + P(78), TR("TYPE", "種類"));
		i = segment(x + P(PAD), y + P(104), w - 2 * P(PAD), P(44), types, 4, n->type);
		if (i != n->type) {
			n->type = i;
			n->exists = 0;
		}
	}
	heading(x + P(PAD), y + P(170) - up, TR("FILE NAME   (A-Z  0-9  -  _)", "ファイル名   (A-Z  0-9  -  _)"));
	fx = x + P(PAD);
	fy = y + P(196) - up;
	fw = w - 2 * P(PAD);
	widget(fx, fy, fw, P(48), &focused, &hot);
	{
		/* the name takes the typing whichever control has the keyboard: only the buttons keep Enter */
		const int on_name = focused || U.layer[U.cur].focus < (n->image ? 1 : 2);

		gfx_round(&U.s, fx, fy, fw, P(48), P(8), C_GROUP);
		gfx_frame(&U.s, fx, fy, fw, P(48), P(8), 1, n->exists ? C_DANGER : on_name ? C_ACCENT : C_LINE);
		if (U.input && U.key >= 0) {
			const char c = key_char(U.key);

			if (U.key == K_BS && n->len > 0) {
				n->name[--n->len] = '\0';
				n->exists = 0;
				U.key = -1;
				U.dirty = 1;
			}
			else if (c && n->len < 64) {
				n->name[n->len++] = c;
				n->name[n->len] = '\0';
				n->exists = 0;
				U.key = -1;
				U.dirty = 1;
			}
			else if (U.key == K_RET && on_name && n->len) {
				result = 1;
				U.key = -1;
			}
		}
		snprintf(shown, sizeof(shown), "%s%s.%s", n->name, on_name ? "_" : "", n->type ? "NHD" : "HDM");
	}
	gfx_text(&U.s, fx + P(16), fy + (P(48) - gfx_line_height(P(F_BODY))) / 2, shown, P(F_BODY), FONT_REGULAR, n->len ? C_TEXT : C_CAP,
		 fw - P(32));
	if (n->exists) {
		gfx_text(&U.s, fx, fy + P(60), TR("A file of that name is already in the folder. Choose another name.", "同じ名前のファイルがフォルダにあります。別の名前にしてください。"), P(F_SMALL), FONT_REGULAR,
			 C_DANGER, fw);
	}
	if (button(x + w - P(PAD) - P(150), y + h - P(PAD) - P(BTN_H), P(150), P(BTN_H), TR("Create", "作成"), n->len ? B_PRIMARY : B_OFF)) {
		result = 1;
	}
	if (button(x + w - P(PAD) - P(150) - P(12) - P(120), y + h - P(PAD) - P(BTN_H), P(120), P(BTN_H), TR("Cancel", "キャンセル"), B_PLAIN) || (U.input && U.key == K_ESC)) {
		result = 2;
	}
	if (result == 1) {
		char path[80];

		if (n->len == 0) {
			return 0;
		}
		/* a name already on the card: the dialog stays, with the reason under the name */
		snprintf(path, sizeof(path), "/%s.%s", n->name, n->type ? "NHD" : "HDM");
		if (hf_attr(path) != -1) {
			n->exists = 1;
			U.dirty = 1;
			return 0;
		}
	}
	return result;
}

/* a blank hard disk image (T98-Next NHD: a 512-byte header, then zeros; 8 heads x 17 sectors x 512 bytes, 15
 * cylinders to the megabyte) or a blank 1.44 MB floppy (zeros). FORMAT in the machine makes it usable. */
static int write_blank(const char *path, int mb)
{
	static UINT8 zero[16384];
	UINT8 head[512];
	UINT64 left = mb ? (UINT64)mb * 15 * 8 * 17 * 512 : 80u * 2 * 18 * 512;
	HFILE f = hf_create(path);
	int ok = 1;

	if (f == NULL) {
		return 0;
	}
	if (mb) {
		const UINT32 cyl = (UINT32)mb * 15;

		memset(head, 0, sizeof(head));
		memcpy(head, "T98HDDIMAGE.R0", 15);
		STOREINTELDWORD(head + 0x110, 512);
		STOREINTELDWORD(head + 0x114, cyl);
		STOREINTELWORD(head + 0x118, 8);
		STOREINTELWORD(head + 0x11a, 17);
		STOREINTELWORD(head + 0x11c, 512);
		ok = hf_write(f, head, sizeof(head)) == sizeof(head);
	}
	while (ok && left) {
		const UINT n = (left < sizeof(zero)) ? (UINT)left : (UINT)sizeof(zero);

		ok = hf_write(f, zero, n) == n;
		left -= n;
	}
	hf_close(f);
	if (!ok) {
		hf_delete(path);
	}
	return ok;
}

static void new_disk(void)
{
	NewDisk n;
	char path[80];

	memset(&n, 0, sizeof(n));
	U.first_focus = 1;			/* the name */
	if (run_layer(newdisk_layer, &n) != 1 || n.len == 0) {
		return;
	}
	snprintf(path, sizeof(path), "/%s.%s", n.name, n.type ? "NHD" : "HDM");
	notice(TR("Creating\xe2\x80\xa6", "作成中\xe2\x80\xa6"), 0);
	notice(write_blank(path, s_newdisk_mb[n.type]) ? TR("Created. Format it in the machine.", "作成しました。PC-98側でフォーマットしてください。") : TR("Could not create it (disk full or write error).", "作成できませんでした（ディスクの空き不足か書き込みエラー）。"), 1800);
}

/* ---- an HDM image from a real drive (fdd_image.c) ---- */
typedef struct {
	fdd_image_t st;
	const char *name;		/* the file's name */
	int	stopping;
} ImgDlg;

static fdd_image_t s_img_shown;

static int img_changed(void)
{
	fdd_image_t st;

	fdd_image_poll(&st);
	return memcmp(&st, &s_img_shown, sizeof(st)) != 0;
}

static int img_layer(void *ctx)
{
	ImgDlg *m = (ImgDlg *)ctx;
	const int w = P(640), h = P(250), lw = w - 2 * P(PAD);
	int x, y;
	char line[200];

	fdd_image_poll(&m->st);
	s_img_shown = m->st;
	dialog_box(w, h, TR("Make an HDM Image", "HDMイメージ作成"), &x, &y);
	gfx_text(&U.s, x + P(PAD), y + P(66), m->name, P(F_SMALL), FONT_REGULAR, C_DIM, lw);
	if (m->st.state == FDI_RUN) {
		const int bw = m->st.cyls ? lw * m->st.cyl / m->st.cyls : 0;

		if (m->stopping) {
			snprintf(line, sizeof(line), "%s", TR("Stopping\xe2\x80\xa6", "中止しています\xe2\x80\xa6"));
		}
		else if (m->st.bad) {
			snprintf(line, sizeof(line), TR("Cylinder %d / %d    Sectors not read: %d", "シリンダ %d / %d　　読めなかったセクタ：%d"), m->st.cyl, m->st.cyls, m->st.bad);
		}
		else {
			snprintf(line, sizeof(line), TR("Cylinder %d / %d", "シリンダ %d / %d"), m->st.cyl, m->st.cyls);
		}
		gfx_text(&U.s, x + P(PAD), y + P(100), line, P(F_BODY), FONT_REGULAR, C_TEXT, lw);
		gfx_round(&U.s, x + P(PAD), y + P(140), lw, P(12), P(6), C_CTRL);
		if (bw > P(12)) {
			gfx_round(&U.s, x + P(PAD), y + P(140), bw, P(12), P(6), C_ACCENT);
		}
		if ((button(x + w - P(PAD) - P(120), y + h - P(PAD) - P(BTN_H), P(120), P(BTN_H), TR("Stop", "中止"), m->stopping ? B_OFF : B_PLAIN) ||
		     (U.input && U.key == K_ESC)) && !m->stopping) {
			m->stopping = 1;
			fdd_image_cancel();
		}
		return 0;
	}
	switch (m->st.state) {
	case FDI_DONE:
		snprintf(line, sizeof(line), "%s", TR("The HDM image was made.", "HDMイメージを作成しました。"));
		break;
	case FDI_CANCELED:
		snprintf(line, sizeof(line), "%s", TR("Stopped. The file was not made.", "中止しました。ファイルは作成していません。"));
		break;
	case FDI_NODISK:
		snprintf(line, sizeof(line), "%s", TR("There is no disk in the drive.", "ドライブにディスクが入っていません。"));
		break;
	case FDI_NOT_HDM:
		snprintf(line, sizeof(line), "%s", TR("Not a 1.2 MB 2HD disk: an HDM cannot hold it.", "1.2MBの2HDではないため、HDMにできません。"));
		break;
	case FDI_NOFILE:
		snprintf(line, sizeof(line), "%s", TR("The file could not be made.", "ファイルを作成できませんでした。"));
		break;
	case FDI_WRITE:
		snprintf(line, sizeof(line), "%s", TR("The file could not be written.", "ファイルに書き込めませんでした。"));
		break;
	default:
		snprintf(line, sizeof(line), "%s", TR("The FDD Link went away.", "FDD Linkが切れました。"));
		break;
	}
	gfx_text(&U.s, x + P(PAD), y + P(100), line, P(F_BODY), FONT_REGULAR, (m->st.state <= FDI_CANCELED) ? C_TEXT : C_DANGER, lw);
	if (m->st.state == FDI_DONE && m->st.bad) {
		snprintf(line, sizeof(line), TR("Sectors not read: %d", "読めなかったセクタ：%d"), m->st.bad);
		gfx_text(&U.s, x + P(PAD), y + P(134), line, P(F_BODY), FONT_REGULAR, C_DANGER, lw);
	}
	if (button(x + w - P(PAD) - P(120), y + h - P(PAD) - P(BTN_H), P(120), P(BTN_H), TR("Close", "閉じる"), B_PRIMARY) ||
	    (U.input && (U.key == K_ESC || U.key == K_RET))) {
		return 1;
	}
	return 0;
}

static void fdd_image_make(void)
{
	static char path[80];
	NewDisk n;
	ImgDlg m;
	int pdrv = 1, i;
	const int nd = fdd_phys_count();

	if (nd < 1) {
		return;
	}
	if (nd > 1) {
		List l;

		memset(&l, 0, sizeof(l));
		for (i = 0; i < nd && i < 2; i++) {
			snprintf(s_names[i], LIST_NAME, "%s", disk_label(i ? FDD_PHYS_MARK "2" : FDD_PHYS_MARK "1"));
			s_tags[i][0] = '\0';
		}
		l.count = i;
		l.title = TR("Make an HDM Image  \xe2\x80\x94  Drive", "HDMイメージ作成  \xe2\x80\x94  ドライブ");
		l.empty = "";
		l.ok = TR("Next", "次へ");
		l.name = s_names;
		l.tag = s_tags;
		l.last_click = -1;
		if (run_layer(list_layer, &l) != 1) {
			return;
		}
		pdrv = l.sel + 1;
	}
	if (fdr_disk_in(pdrv - 1) == 0) {
		notice(TR("There is no disk in the drive.", "ドライブにディスクが入っていません。"), 1500);
		return;
	}
	memset(&n, 0, sizeof(n));
	n.image = 1;
	U.first_focus = 0;			/* the name */
	if (run_layer(newdisk_layer, &n) != 1 || n.len == 0) {
		return;
	}
	snprintf(path, sizeof(path), "/%s.HDM", n.name);
	if (!fdd_image_start(pdrv, path)) {
		notice(TR("The FDD Link drive could not be used.", "FDD Linkのドライブを使えませんでした。"), 1500);
		return;
	}
	memset(&m, 0, sizeof(m));
	m.name = path + 1;
	memset(&s_img_shown, 0, sizeof(s_img_shown));
	U.watch = img_changed;
	run_layer(img_layer, &m);
	U.watch = NULL;
	fdd_image_end();			/* (stopped first if the program is ending) */
}

/* ---- screenshot ---- */
static char s_last_shot[32];

static void png_out(void *ctx, void *data, int size)
{
	hf_write((HFILE)ctx, data, (UINT)size);
}

/* the machine's picture, at its own size, as SHOTnnnn.PNG beside the images */
static void screenshot(void)
{
	int w, h, i, n;
	const UINT16 *src = U.p->picture(&w, &h);
	UINT8 *rgb;
	char path[32];
	HFILE f;

	if (src == NULL || (rgb = (UINT8 *)malloc((size_t)w * (size_t)h * 3)) == NULL) {
		snprintf(s_last_shot, sizeof(s_last_shot), "%s", TR("Failed", "失敗"));
		return;
	}
	for (i = 0; i < w * h; i++) {
		const unsigned v = src[i];

		rgb[3 * i] = (UINT8)((v >> 11) * 255 / 31);
		rgb[3 * i + 1] = (UINT8)(((v >> 5) & 63) * 255 / 63);
		rgb[3 * i + 2] = (UINT8)((v & 31) * 255 / 31);
	}
	for (n = 1; n < 10000; n++) {
		snprintf(path, sizeof(path), "/SHOT%04d.PNG", n);
		if (hf_attr(path) == -1) {
			break;
		}
	}
	f = hf_create(path);
	if (f && stbi_write_png_to_func(png_out, f, w, h, 3, rgb, w * 3)) {
		snprintf(s_last_shot, sizeof(s_last_shot), "%s", path + 1);
	}
	else {
		snprintf(s_last_shot, sizeof(s_last_shot), "%s", TR("Failed", "失敗"));
	}
	if (f) {
		hf_close(f);
	}
	free(rgb);
}

/* ---- state save: ten slots on the card ----
 * A slot is STATE/SLOTnn.STA: a header, the picture at a quarter size, then the stream pc98_state_save() writes.
 * The stream is only good for the build that wrote it, so the header carries the build's mark and a slot of
 * another build is listed but asks before it is loaded. */
#define ST_SLOTS	10
#define ST_TW		160
#define ST_TH		100
#define ST_VER		1

typedef struct {
	char	magic[4];		/* "98PS" */
	UINT32	ver;
	char	build[32];		/* the program that wrote it */
	SINT64	time;			/* seconds since 1970; 0: the clock was not set */
	UINT32	seq;			/* saves counted up over the slots: shown when there is no clock */
	UINT32	thumb_w, thumb_h;	/* 0: no picture follows */
	char	name[96];		/* FDD1's image, or the hard disk's when FDD1 is empty */
} StHdr;

typedef struct {
	UINT8	used, bad, other, thumb;
	SINT64	time;
	UINT32	seq;
	char	name[96];
} StSlot;

typedef struct {
	StSlot	slot[ST_SLOTS];
	UINT16	thumb[ST_TW * ST_TH];
	int	thumb_of;		/* the slot `thumb` shows, -1 none */
	int	sel;
} StateDlg;

static const char s_build[32] = PC98PI_ZERO2W_VERSION " " __DATE__ " " __TIME__;

static void st_path(char *out, size_t cap, int slot, int tmp)
{
	snprintf(out, cap, "%s/STATE/SLOT%02d.%s", pal_root(), slot + 1, tmp ? "TMP" : "STA");
}

static void st_scan(StateDlg *d, int i)
{
	StSlot *s = &d->slot[i];
	char path[MAX_PATH + 32];
	StHdr h;
	FILE *f;

	memset(s, 0, sizeof(*s));
	st_path(path, sizeof(path), i, 0);
	f = fopen(path, "rb");
	if (f == NULL) {
		return;
	}
	s->used = 1;
	if (fread(&h, 1, sizeof(h), f) != sizeof(h) || memcmp(h.magic, "98PS", 4) || h.ver != ST_VER) {
		s->bad = 1;
	}
	else {
		s->other = memcmp(h.build, s_build, sizeof(h.build)) != 0;
		s->thumb = h.thumb_w == ST_TW && h.thumb_h == ST_TH;
		s->time = h.time;
		s->seq = h.seq;
		h.name[sizeof(h.name) - 1] = '\0';
		snprintf(s->name, sizeof(s->name), "%s", h.name);
	}
	fclose(f);
}

static void st_thumb(StateDlg *d, int i)
{
	char path[MAX_PATH + 32];
	FILE *f;

	d->thumb_of = -1;
	if (!d->slot[i].used || d->slot[i].bad || !d->slot[i].thumb) {
		return;
	}
	st_path(path, sizeof(path), i, 0);
	f = fopen(path, "rb");
	if (f == NULL) {
		return;
	}
	if (fseek(f, sizeof(StHdr), SEEK_SET) == 0 && fread(d->thumb, 2, ST_TW * ST_TH, f) == ST_TW * ST_TH) {
		d->thumb_of = i;
	}
	fclose(f);
}

static int st_wr(void *ctx, const void *p, size_t n) { return fwrite(p, 1, n, (FILE *)ctx) == n ? 0 : -1; }
static int st_rd(void *ctx, void *p, size_t n) { return fread(p, 1, n, (FILE *)ctx) == n ? 0 : -1; }

/* written under another name and renamed over the slot: a full card leaves the old slot as it was */
static int st_save(StateDlg *d, int slot)
{
	char path[MAX_PATH + 32], tmp[MAX_PATH + 32], dir[MAX_PATH + 16];
	const char *img = (g_settings.fdd_image[0][0] > ' ') ? g_settings.fdd_image[0] : g_settings.hdd_image[0], *base = strrchr(img, '/');
	const time_t now = time(NULL);
	const UINT16 *pic;
	UINT16 *small;
	StHdr h;
	FILE *f;
	int w, hh, i, x, y, ok;

	snprintf(dir, sizeof(dir), "%s/STATE", pal_root());
	mkdir(dir, 0777);
	st_path(path, sizeof(path), slot, 0);
	st_path(tmp, sizeof(tmp), slot, 1);
	memset(&h, 0, sizeof(h));
	memcpy(h.magic, "98PS", 4);
	h.ver = ST_VER;
	memcpy(h.build, s_build, sizeof(h.build));
	h.time = (now >= 1609459200) ? (SINT64)now : 0;
	for (i = 0; i < ST_SLOTS; i++) {
		if (d->slot[i].used && !d->slot[i].bad && d->slot[i].seq > h.seq) {
			h.seq = d->slot[i].seq;
		}
	}
	h.seq++;
	snprintf(h.name, sizeof(h.name), "%s", base ? base + 1 : img);
	pic = U.p->picture(&w, &hh);
	small = (UINT16 *)malloc(sizeof(UINT16) * ST_TW * ST_TH);
	if (pic && small && w >= ST_TW * 4 && hh >= ST_TH * 4) {		/* a quarter size: 4 x 4 dots averaged */
		for (y = 0; y < ST_TH; y++) {
			for (x = 0; x < ST_TW; x++) {
				unsigned r = 0, g = 0, b = 0, j;

				for (j = 0; j < 16; j++) {
					const unsigned v = pic[(size_t)(y * 4 + j / 4) * w + x * 4 + j % 4];

					r += v >> 11;
					g += (v >> 5) & 63;
					b += v & 31;
				}
				small[y * ST_TW + x] = (UINT16)(((r / 16) << 11) | ((g / 16) << 5) | (b / 16));
			}
		}
		h.thumb_w = ST_TW;
		h.thumb_h = ST_TH;
	}
	f = fopen(tmp, "wb");
	ok = f != NULL && fwrite(&h, 1, sizeof(h), f) == sizeof(h);
	if (ok && h.thumb_w) {
		ok = fwrite(small, 2, ST_TW * ST_TH, f) == ST_TW * ST_TH;
	}
	if (ok) {
		const Pc98StateOut out = { st_wr, f };

		ok = pc98_state_save(&out) == 0;
	}
	if (f) {
		if (fflush(f) || fsync(fileno(f))) ok = 0;
		if (fclose(f)) ok = 0;
	}
	free(small);
	if (ok) {
		ok = rename(tmp, path) == 0;
	}
	if (!ok) {
		remove(tmp);
	}
	return ok;
}

/* 0 loaded, 1 not a slot file, 3 the loader refused it (the machine was reset) */
static int st_load(int slot)
{
	char path[MAX_PATH + 32];
	StHdr h;
	FILE *f;
	int rc, i;

	st_path(path, sizeof(path), slot, 0);
	f = fopen(path, "rb");
	if (f == NULL) {
		return 1;
	}
	if (fread(&h, 1, sizeof(h), f) != sizeof(h) || memcmp(h.magic, "98PS", 4) || h.ver != ST_VER ||
	    (h.thumb_w && fseek(f, (long)h.thumb_w * (long)h.thumb_h * 2, SEEK_CUR))) {
		fclose(f);
		return 1;
	}
	{
		const Pc98StateIn in = { st_rd, f };

		rc = pc98_state_load(&in);
	}
	fclose(f);
	if (rc) {
		return 3;
	}
	/* the drives now hold what the slot had in them */
	for (i = 0; i < 4; i++) {
		pcs_copy(g_settings.fdd_image[i], g_state_media.path[i], sizeof(g_settings.fdd_image[i]));
	}
	pcs_copy(g_settings.hdd_image[0], g_state_media.path[4], sizeof(g_settings.hdd_image[0]));
	pcs_copy(g_settings.hdd_image[1], g_state_media.path[5], sizeof(g_settings.hdd_image[1]));
	pcs_copy(g_settings.cd_image, g_state_media.path[6], sizeof(g_settings.cd_image));
	return 0;
}

static void st_when(const StSlot *s, char *out, size_t cap)
{
	if (s->time >= 1609459200) {
		const time_t t = (time_t)s->time;
		struct tm tmv;

		localtime_r(&t, &tmv);
		snprintf(out, cap, "%04d-%02d-%02d %02d:%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min);
	}
	else {
		snprintf(out, cap, TR("Save #%u", "保存 #%u"), (unsigned)s->seq);
	}
}

enum { ST_NONE, ST_SAVE, ST_LOAD, ST_DELETE, ST_CLOSE };

static int state_layer(void *ctx)
{
	StateDlg *d = (StateDlg *)ctx;
	const int w = P(1000), rh = P(46), h = P(76) + rh * ST_SLOTS + P(100);
	const int tw = P(320), th = P(200);
	const StSlot *s;
	int x, y, lx, ly, lw, i, focused, hot, result = ST_NONE, bx, by;

	dialog_box(w, h, TR("State Save", "ステートセーブ"), &x, &y);
	lx = x + P(PAD);
	ly = y + P(76);
	lw = w - 2 * P(PAD) - tw - P(24);
	gfx_round(&U.s, lx, ly, lw, rh * ST_SLOTS, P(10), C_GROUP);
	widget(lx, ly, lw, rh * ST_SLOTS, &focused, &hot);
	if (focused) {
		if (is_up(U.key) && d->sel > 0) d->sel--;
		if (is_down(U.key) && d->sel < ST_SLOTS - 1) d->sel++;
		if (is_up(U.key) || is_down(U.key)) U.key = -1;
	}
	for (i = 0; i < ST_SLOTS; i++) {
		const int ry = ly + i * rh, over = hot && inside(lx, ry, lw, rh);
		char label[16], when[32];

		s = &d->slot[i];
		if (i == d->sel) {
			gfx_round(&U.s, lx + P(4), ry + P(3), lw - P(8), rh - P(6), P(7), C_SEL);
		}
		else if (over) {
			gfx_round(&U.s, lx + P(4), ry + P(3), lw - P(8), rh - P(6), P(7), C_CTRL);
		}
		if (over && U.pressed) {
			d->sel = i;
			U.dirty = 1;
		}
		snprintf(label, sizeof(label), TR("Slot %d", "スロット %d"), i + 1);
		gfx_text(&U.s, lx + P(20), ry + (rh - gfx_line_height(P(F_BODY))) / 2, label, P(F_BODY), FONT_REGULAR,
			 s->used ? ((i == d->sel) ? C_SELTEXT : C_TEXT) : C_CAP, 0);
		if (!s->used) {
			snprintf(when, sizeof(when), "%s", TR("Empty", "空き"));
		}
		else if (s->bad) {
			snprintf(when, sizeof(when), "%s", TR("Unreadable", "読めません"));
		}
		else {
			st_when(s, when, sizeof(when));
		}
		{
			const int col = gfx_text_width(TR("Slot 10", "スロット 10"), P(F_BODY), FONT_REGULAR) + P(44);
			const int wx = (col > P(120)) ? col : P(120);

			gfx_text(&U.s, lx + wx, ry + (rh - gfx_line_height(P(F_BODY))) / 2, when, P(F_BODY), FONT_REGULAR, s->used ? C_DIM : C_CAP, 0);
			if (s->used && !s->bad) {
				gfx_text(&U.s, lx + wx + P(210), ry + (rh - gfx_line_height(P(F_BODY))) / 2, s->name, P(F_BODY), FONT_REGULAR, C_DIM,
					 lw - wx - P(230));
			}
		}
	}
	focus_ring(lx, ly, lw, rh * ST_SLOTS, P(10), focused);

	/* the selected slot's picture */
	if (d->thumb_of != d->sel) {
		st_thumb(d, d->sel);
		if (d->thumb_of != d->sel) {
			d->thumb_of = -2 - d->sel;		/* looked, nothing there: do not look again every frame */
		}
	}
	s = &d->slot[d->sel];
	bx = x + w - P(PAD) - tw;
	gfx_round(&U.s, bx, ly, tw, th, P(10), C_GROUP);
	if (d->thumb_of == d->sel) {
		gfx_blit565(&U.s, bx + P(4), ly + P(4), tw - P(8), th - P(8), d->thumb, ST_TW, ST_TH, ST_TW);
	}
	else {
		text_centered(bx, ly, tw, th, s->used ? TR("No picture", "画像なし") : TR("Empty", "空き"), P(F_BODY), FONT_REGULAR, C_CAP);
	}
	if (s->used && !s->bad) {
		gfx_text(&U.s, bx, ly + th + P(14), s->name, P(F_SMALL), FONT_REGULAR, C_DIM, tw);
	}
	if (s->used && (s->bad || s->other)) {
		gfx_text(&U.s, bx, ly + th + P(42), s->bad ? TR("Not a state file", "ステートファイルではありません") : TR("Saved by another version", "別のバージョンで保存"), P(F_SMALL), FONT_MEDIUM, C_ACCENT, tw);
	}

	by = y + h - P(PAD) - P(BTN_H);
	if (button(x + P(PAD), by, P(120), P(BTN_H), TR("Save", "保存"), B_PRIMARY)) result = ST_SAVE;
	if (button(x + P(PAD) + P(132), by, P(120), P(BTN_H), TR("Load", "ロード"), (s->used && !s->bad) ? B_PLAIN : B_OFF)) result = ST_LOAD;
	if (button(x + P(PAD) + P(264), by, P(120), P(BTN_H), TR("Delete", "削除"), s->used ? B_DANGER : B_OFF)) result = ST_DELETE;
	if (button(x + w - P(PAD) - P(120), by, P(120), P(BTN_H), TR("Close", "閉じる"), B_PLAIN) || (U.input && U.key == K_ESC)) result = ST_CLOSE;
	return result;
}

/* 1: a state was loaded - the window closes and the machine runs */
static int state_dialog(void)
{
	static StateDlg d;
	char q[96], path[MAX_PATH + 32];
	int i, loaded = 0;

	memset(&d, 0, sizeof(d));
	d.thumb_of = -1;
	for (i = 0; i < ST_SLOTS; i++) {
		st_scan(&d, i);
	}
	if (U.depth >= MAX_LAYERS) {
		return 0;
	}
	U.layer[U.depth].fn = state_layer;
	U.layer[U.depth].ctx = &d;
	U.layer[U.depth].focus = 0;
	U.depth++;
	U.dirty = 1;
	for (;;) {
		const int act = frame();
		const StSlot *s = &d.slot[d.sel];

		if (act == ST_CLOSE || U.quit) {
			break;
		}
		if (act == ST_SAVE) {
			snprintf(q, sizeof(q), TR("Slot %d already holds a state.", "スロット %d には保存済みのステートがあります。"), d.sel + 1);
			if (!s->used || confirm(TR("Overwrite the slot?", "上書きしますか？"), q, TR("Overwrite", "上書き"), 0)) {
				notice(TR("Saving\xe2\x80\xa6", "保存中\xe2\x80\xa6"), 0);
				i = st_save(&d, d.sel);
				st_scan(&d, d.sel);
				d.thumb_of = -1;
				notice(i ? TR("Saved.", "保存しました。") : TR("Could not save (disk full or write error).", "保存できませんでした（空き不足か書き込みエラー）。"), 1200);
			}
		}
		else if (act == ST_LOAD) {
			if (!s->other || confirm(TR("Load this state?", "このステートをロードしますか？"), TR("It was saved by another version and may not load.", "別のバージョンで保存されたため、ロードできないことがあります。"), TR("Load", "ロード"), 0)) {
				notice(TR("Loading\xe2\x80\xa6", "ロード中\xe2\x80\xa6"), 0);
				i = st_load(d.sel);
				if (i == 0) {
					loaded = 1;
					break;
				}
				notice((i == 3) ? TR("This version cannot read it. The machine was reset.", "このバージョンでは読めません。マシンをリセットしました。") : TR("Not a state file.", "ステートファイルではありません。"), 1800);
			}
		}
		else if (act == ST_DELETE) {
			snprintf(q, sizeof(q), TR("The state in slot %d will be gone.", "スロット %d のステートは消えます。"), d.sel + 1);
			if (confirm(TR("Delete the slot?", "削除しますか？"), q, TR("Delete", "削除"), 1)) {
				st_path(path, sizeof(path), d.sel, 0);
				remove(path);
				st_scan(&d, d.sel);
				d.thumb_of = -1;
			}
		}
	}
	U.depth--;
	U.dirty = 1;
	return loaded;
}

/* ---- Bluetooth ---- */
#define BT_MAX	16

typedef struct {
	BtDevice dev[BT_MAX];
	int	count, sel;
	UINT64	next_scan;
} BtDlg;

static int bt_add_layer(void *ctx)
{
	BtDlg *b = (BtDlg *)ctx;
	const int w = P(720), rh = P(LIST_ROW_H), rows = 7, h = P(120) + rh * rows + P(84);
	int x, y, lx, ly, lw, i, focused, hot, result = 0;

	if (pal_now_us() >= b->next_scan) {			/* what is in range changes: look again every two seconds */
		char keep[18];

		snprintf(keep, sizeof(keep), "%s", (b->sel < b->count) ? b->dev[b->sel].addr : "");
		b->count = U.p->bt_list(b->dev, BT_MAX, 1);
		for (i = 0; i < b->count; i++) {
			if (!strcmp(b->dev[i].addr, keep)) {
				b->sel = i;
			}
		}
		if (b->sel >= b->count) {
			b->sel = b->count ? b->count - 1 : 0;
		}
		b->next_scan = pal_now_us() + 2000000;
	}
	U.dirty = 1;						/* keeps the frames coming while it scans */
	dialog_box(w, h, TR("Add a Bluetooth device", "Bluetoothデバイスを追加"), &x, &y);
	gfx_text(&U.s, x + P(PAD), y + P(66), TR("Put the keyboard, mouse or game pad into pairing mode.", "キーボード、マウス、ゲームパッドをペアリングモードにしてください。"), P(F_SMALL), FONT_REGULAR, C_DIM,
		 w - 2 * P(PAD));
	lx = x + P(PAD);
	ly = y + P(104);
	lw = w - 2 * P(PAD);
	gfx_round(&U.s, lx, ly, lw, rh * rows, P(10), C_GROUP);
	widget(lx, ly, lw, rh * rows, &focused, &hot);
	if (focused) {
		if (is_up(U.key) && b->sel > 0) b->sel--;
		if (is_down(U.key) && b->sel < b->count - 1) b->sel++;
		if (is_up(U.key) || is_down(U.key)) U.key = -1;
		if (U.key == K_RET && b->count) {
			result = 1;
			U.key = -1;
		}
	}
	if (b->count == 0) {
		text_centered(lx, ly, lw, rh * rows, TR("Searching\xe2\x80\xa6", "検索中\xe2\x80\xa6"), P(F_BODY), FONT_REGULAR, C_CAP);
	}
	for (i = 0; i < rows && i < b->count; i++) {
		const int ry = ly + i * rh, over = hot && inside(lx, ry, lw, rh);

		if (i == b->sel) {
			gfx_round(&U.s, lx + P(4), ry + P(3), lw - P(8), rh - P(6), P(7), C_SEL);
		}
		else if (over) {
			gfx_round(&U.s, lx + P(4), ry + P(3), lw - P(8), rh - P(6), P(7), C_CTRL);
		}
		if (over && U.pressed) {
			b->sel = i;
		}
		gfx_text(&U.s, lx + P(20), ry + (rh - gfx_line_height(P(F_BODY))) / 2, b->dev[i].name[0] ? b->dev[i].name : b->dev[i].addr, P(F_BODY),
			 FONT_REGULAR, (i == b->sel) ? C_SELTEXT : C_TEXT, lw - P(220));
		gfx_text(&U.s, lx + lw - P(190), ry + (rh - gfx_line_height(P(F_SMALL))) / 2, b->dev[i].addr, P(F_SMALL), FONT_REGULAR, C_CAP, 0);
	}
	focus_ring(lx, ly, lw, rh * rows, P(10), focused);
	if (button(x + w - P(PAD) - P(150), y + h - P(PAD) - P(BTN_H), P(150), P(BTN_H), TR("Pair", "ペアリング"), b->count ? B_PRIMARY : B_OFF)) {
		result = 1;
	}
	if (button(x + w - P(PAD) - P(150) - P(12) - P(120), y + h - P(PAD) - P(BTN_H), P(120), P(BTN_H), TR("Cancel", "キャンセル"), B_PLAIN) || (U.input && U.key == K_ESC)) {
		result = 2;
	}
	return result;
}

static void bt_add(void)
{
	static BtDlg b;

	memset(&b, 0, sizeof(b));
	if (run_layer(bt_add_layer, &b) == 1 && b.sel < b.count) {
		notice(TR("Pairing\xe2\x80\xa6", "ペアリング中\xe2\x80\xa6"), 0);
		notice(U.p->bt_pair(b.dev[b.sel].addr) == 0 ? TR("Paired.", "ペアリングしました。") : TR("Could not pair with it.", "ペアリングできませんでした。"), 1500);
	}
	U.p->bt_list(b.dev, BT_MAX, 0);				/* stop looking */
}

/* ---- the window ---- */
enum { PG_DISKS, PG_SYSTEM, PG_DISPLAY, PG_SOUND, PG_BLUETOOTH, PG_TOOLS, PG_ABOUT, PG_COUNT };

static int s_page;
static int s_focus = -1;		/* the window's focused widget when it last closed (the footer's buttons aside): it
					 * opens there again (-1: the page's side item) */
static int s_kbd;			/* the keyboard was in use as it closed */
static int s_result;			/* MENU_* once the window is to close */
static BtDevice s_bt[BT_MAX];
static int s_bt_count;
static UINT64 s_bt_next;

static const UINT8 s_ladder[] = { 1, 2, 3, 4, 5, 6, 8, 10, 12, 16, 20, 24 };	/* to what the board keeps up with (75 M clocks a second at the most demanding) */

static void page_disks(int x, int y, int w)
{
	int d;

	heading(x, y, TR("DRIVES", "ドライブ"));
	group_begin(x, y + P(30), w, 4);
	for (d = 0; d < 4; d++) {
		const char *path = drive_path(d);
		const int pending = (d == DRV_CD) ? ((path[0] != 0) != (atapi_fitted() != 0)) : 0;
		const int ry = row(drive_name(d), pending ? TR("after Reset", "リセット後") : NULL), by = ry + (P(ROW_H) - P(BTN_H)) / 2;
		const int bx2 = x + w - P(16) - P(96), bx1 = bx2 - P(10) - P(120);

		row_value(ry, x + P(210), bx1 - P(20), path[0] ? disk_label(path) : TR("Empty", "なし"), path[0] ? C_TEXT : C_CAP);
		if (button(bx1, by, P(120), P(BTN_H), TR("Choose\xe2\x80\xa6", "選択\xe2\x80\xa6"), B_PLAIN)) {
			post(A_CHOOSE_IMAGE, d);
		}
		if (button(bx2, by, P(96), P(BTN_H), TR("Eject", "取り出し"), path[0] ? B_PLAIN : B_OFF)) {
			post(A_EJECT, d);
		}
	}
	gfx_text(&U.s, x, y + P(30) + P(ROW_H) * 4 + P(16), TR("A hard disk image is opened when the machine is reset.", "ハードディスクイメージはリセット時に開かれます。"), P(F_SMALL), FONT_REGULAR,
		 C_CAP, w);
	if (button(x, y + P(30) + P(ROW_H) * 4 + P(60), P(220), P(BTN_H), TR("Create New Disk\xe2\x80\xa6", "新しいディスクを作成\xe2\x80\xa6"), B_PLAIN)) {
		post(A_NEW_DISK, 0);
	}
}

static void page_system(int x, int y, int w)
{
	static const char *const cpus[3] = { "V30", "80286", "80386" }, *const fam[2] = { "10 MHz", "8 MHz" };
	const unsigned mhz100 = (unsigned)((UINT64)g_settings.base_clock * g_settings.clock_mul / 10000u);
	const int cw = P(430), cx = x + w - P(16) - cw;
	const int cap = P(34);			/* the room of a note under a group */
	const char *const later = TR("Takes effect after Reset.", "リセット後に有効になります");
	char v[40];
	int ry, i, at = 0, now;

	heading(x, y, TR("PROCESSOR", "プロセッサ"));
	group_begin(x, y + P(30), w, 3);
	ry = row("CPU", NULL);
	g_cpu_mode = segment(cx, ry + (P(ROW_H) - P(BTN_H)) / 2, cw, P(BTN_H), cpus, 3, g_cpu_mode);
	ry = row(TR("CPU Clock", "CPUクロック"), NULL);
	g_settings.base_clock = segment(cx, ry + (P(ROW_H) - P(BTN_H)) / 2, cw, P(BTN_H), fam, 2, g_settings.base_clock == CLK_BASE8)
		? CLK_BASE8 : CLK_BASE5;
	ry = row(TR("Multiplier", "倍率"), NULL);
	for (i = 0; i < NELEMENTS(s_ladder); i++) {
		if (s_ladder[i] <= g_settings.clock_mul) {
			at = i;
		}
	}
	snprintf(v, sizeof(v), "%u.%02u MHz  \xc3\x97%u", mhz100 / 100, mhz100 % 100, (unsigned)g_settings.clock_mul);
	{
		/* the room of the widest value ("99.99 MHz x42"), so that the slider does not move as the value changes */
		const int vw = gfx_text_width("99.99 MHz  \xc3\x97" "42", P(F_BODY), FONT_REGULAR) + P(16);

		now = slider(cx, ry + (P(ROW_H) - P(BTN_H)) / 2, cw - vw, P(BTN_H), at, NELEMENTS(s_ladder));
		row_value(ry, cx + cw - vw + P(8), cx + cw, v, C_DIM);
	}
	if (now != at) {
		g_settings.clock_mul = s_ladder[now];
		U.p->set_speed(g_settings.clock_mul);
	}
	if (g_cpu_mode != g_cpu_mode_boot || g_settings.base_clock != g_mach.base_clock) {
		gfx_text(&U.s, x, y + P(30) + P(ROW_H) * 3 + P(12), later, P(F_SMALL), FONT_REGULAR, C_ACCENT, w);
	}

	heading(x, y + P(30) + P(ROW_H) * 3 + cap + P(28), TR("GRAPHICS", "グラフィック"));
	group_begin(x, y + P(30) + P(ROW_H) * 3 + cap + P(58), w, 1);
	{
		const char *const gdc[6] = { "2.5 MHz", "5 MHz", "10 MHz", "20 MHz", TR("With CPU", "CPU連動"), TR("No Wait", "ウェイトなし") };
		const int gw = w - P(16) - P(220);

		ry = row(TR("GDC Clock", "GDCクロック"), NULL);
		g_settings.gdc_clock = (UINT8)segment(x + w - P(16) - gw, ry + (P(ROW_H) - P(BTN_H)) / 2, gw, P(BTN_H), gdc, GDC_CLK_COUNT,
						      g_settings.gdc_clock);
	}
	/* the speed counts at once; whether the programs are told 2.5 MHz or 5 MHz (DIP switch 2-8) only at a reset */
	if ((g_settings.gdc_clock != GDC_CLK_2_5) != (s_gdc_boot != GDC_CLK_2_5)) {
		gfx_text(&U.s, x, y + P(30) + P(ROW_H) * 4 + cap + P(58) + P(12), later, P(F_SMALL), FONT_REGULAR, C_ACCENT, w);
	}

	heading(x, y + P(30) + P(ROW_H) * 4 + cap + P(58) + P(60), "ROM");
	group_begin(x, y + P(30) + P(ROW_H) * 4 + cap + P(58) + P(90), w, 2);
	for (i = 0; i < 2; i++) {
		const char *f = i ? g_font_file : g_bios_file;
		const int bx = x + w - P(16) - P(120);

		ry = row(i ? TR("Font", "フォント") : "BIOS", NULL);
		row_value(ry, x + P(210), bx - P(20), f[0] ? f + 1 : TR("Built-in", "内蔵"), C_DIM);
		if (button(bx, ry + (P(ROW_H) - P(BTN_H)) / 2, P(120), P(BTN_H), TR("Choose\xe2\x80\xa6", "選択\xe2\x80\xa6"), B_PLAIN)) {
			post(A_CHOOSE_ROM, i);
		}
	}
}

static void page_display(int x, int y, int w)
{
	const char *const size[2] = { TR("Fit to Screen", "画面に合わせる"), TR("Whole Multiple", "整数倍") };
	const char *const l200[3] = { TR("Standard", "標準"), TR("Doubled", "2倍"), TR("Interpolated", "補間") };
	const char *const uisize[3] = { TR("Standard", "標準"), TR("Large", "大"), TR("Largest", "特大") };
	static const char *const lang[2] = { "English", "日本語" };	/* each in its own language */
	const int cw = P(430), cx = x + w - P(16) - cw;
	int ry, v;

	heading(x, y, TR("PICTURE", "画面"));
	group_begin(x, y + P(30), w, 3);
	ry = row(TR("Picture Size", "表示サイズ"), NULL);
	v = segment(cx, ry + (P(ROW_H) - P(BTN_H)) / 2, cw, P(BTN_H), size, 2, U.p->scale());
	if (v != U.p->scale()) {
		U.p->set_scale(v);
	}
	ry = row(TR("200-Line Graphics", "200ライン表示"), NULL);
	v = segment(cx, ry + (P(ROW_H) - P(BTN_H)) / 2, cw, P(BTN_H), l200, 3, g_line200);
	if (v != g_line200) {
		g_line200 = v;
		video_set_line200(v);
		video_redraw_all();
	}
	ry = row(TR("Drive Lamps", "アクセスランプ"), NULL);
	v = toggle(x + w - P(16) - P(52), ry + (P(ROW_H) - P(30)) / 2, U.p->lamps());
	if (v != U.p->lamps()) {
		U.p->set_lamps(v);
	}

	heading(x, y + P(30) + P(ROW_H) * 3 + P(28), TR("SETTINGS WINDOW", "設定ウィンドウ"));
	group_begin(x, y + P(30) + P(ROW_H) * 3 + P(58), w, 2);
	ry = row(TR("Window Size", "ウィンドウサイズ"), NULL);
	v = segment(cx, ry + (P(ROW_H) - P(BTN_H)) / 2, cw, P(BTN_H), uisize, 3, s_ui_size);
	if (v != s_ui_size) {
		s_ui_size = v;
		ui_scale();
		U.dirty = 1;
	}
	ry = row(s_lang ? "言語" : "Language", NULL);
	s_lang = segment(cx, ry + (P(ROW_H) - P(BTN_H)) / 2, cw, P(BTN_H), lang, 2, s_lang);

	heading(x, y + P(30) + P(ROW_H) * 5 + P(86), TR("MOUSE", "マウス"));
	group_begin(x, y + P(30) + P(ROW_H) * 5 + P(116), w, 1);
	{
		static const char *const spd[MOUSE_SPEED_N] = { "×" "0.25", "×" "0.5", "×" "0.75", "×" "1", "×" "1.5" };

		ry = row(TR("Movement", "移動量"), NULL);
		g_mouse_speed = segment(cx, ry + (P(ROW_H) - P(BTN_H)) / 2, cw, P(BTN_H), spd, MOUSE_SPEED_N, g_mouse_speed);
	}
}

static void page_sound(int x, int y, int w)
{
	const char *const fx[5] = { TR("Original", "オリジナル"), TR("Hall", "ホール"), TR("Synthesizer", "シンセサイザー"), TR("Orchestra", "オーケストラ"),
				    TR("Symphony", "シンフォニー") };
	static const int fx_mode[5] = { 0, 2, 3, 4, 5 };
	const int nfx = symphony_available() ? 5 : 4;	/* Symphony needs its recordings (SYMPHONY.BNK) on the card */
	const int cw = P(760), cx = x + w - P(16) - cw;	/* each of the five choices with room for its word */
	char v[16];
	int ry, i, at = 0, now;

	heading(x, y, TR("OUTPUT", "出力"));
	group_begin(x, y + P(30), w, 2);
	ry = row(TR("Volume", "音量"), NULL);
	at = (U.p->volume() + 5) / 10;
	now = slider(cx, ry + (P(ROW_H) - P(BTN_H)) / 2, cw - P(80), P(BTN_H), at, 11);
	if (now != at) {
		U.p->set_volume(now * 10);
	}
	snprintf(v, sizeof(v), "%d%%", U.p->volume());
	row_value(ry, cx + cw - P(70), cx + cw, v, C_DIM);
	ry = row(TR("FM Sound", "FM音源"), NULL);
	for (i = 0, at = 0; i < nfx; i++) {
		if (fx_mode[i] == audio_get_fx()) {
			at = i;
		}
	}
	now = segment(cx, ry + (P(ROW_H) - P(BTN_H)) / 2, cw, P(BTN_H), fx, nfx, at);
	if (now != at) {
		audio_set_fx(fx_mode[now]);
	}
	gfx_text(&U.s, x, y + P(30) + P(ROW_H) * 2 + P(16), TR("Synthesizer, Orchestra and Symphony replace the chip's instruments and take more processor time.",
		 "シンセサイザー・オーケストラ・シンフォニーは音色を差し替えるため、処理の負荷が増えます。"), P(F_SMALL), FONT_REGULAR, C_CAP, w);
}

static void page_bluetooth(int x, int y, int w)
{
	int i, rows;

	if (pal_now_us() >= s_bt_next) {
		s_bt_count = U.p->bt_list(s_bt, BT_MAX, 0);
		s_bt_next = pal_now_us() + 3000000;
	}
	rows = s_bt_count ? s_bt_count : 1;
	heading(x, y, TR("PAIRED DEVICES", "ペアリング済みデバイス"));
	group_begin(x, y + P(30), w, rows);
	if (s_bt_count == 0) {
		text_centered(x, y + P(30), w, P(ROW_H), TR("No devices are paired.", "ペアリング済みのデバイスはありません。"), P(F_BODY), FONT_REGULAR, C_CAP);
	}
	for (i = 0; i < s_bt_count; i++) {
		const int ry = row(s_bt[i].name[0] ? s_bt[i].name : s_bt[i].addr, NULL), bx = x + w - P(16) - P(110);

		row_value(ry, x + P(360), bx - P(20), s_bt[i].connected ? TR("Connected", "接続中") : TR("Not connected", "未接続"), s_bt[i].connected ? C_ACCENT : C_CAP);
		if (button(bx, ry + (P(ROW_H) - P(BTN_H)) / 2, P(110), P(BTN_H), TR("Remove", "削除"), B_DANGER)) {
			post(A_BT_REMOVE, i);
		}
	}
	if (button(x, y + P(30) + P(ROW_H) * rows + P(24), P(200), P(BTN_H), TR("Add Device\xe2\x80\xa6", "デバイスを追加\xe2\x80\xa6"), B_PLAIN)) {
		post(A_BT_ADD, 0);
	}
}

static void page_tools(int x, int y, int w)
{
	const int bx = x + w - P(16) - P(120), phys = fdd_phys_count() ? 1 : 0;	/* the board's drives: images of them */
	int ry;

	heading(x, y, TR("TOOLS", "ツール"));
	group_begin(x, y + P(30), w, 2 + phys);
	ry = row(TR("Screenshot", "スクリーンショット"), NULL);
	row_value(ry, x + P(210), bx - P(20), s_last_shot[0] ? s_last_shot : TR("Saved beside the disk images as a PNG", "ディスクイメージと同じ場所にPNGで保存"), s_last_shot[0] ? C_TEXT : C_CAP);
	if (button(bx, ry + (P(ROW_H) - P(BTN_H)) / 2, P(120), P(BTN_H), TR("Save", "保存"), B_PLAIN)) {
		post(A_SCREENSHOT, 0);
	}
	ry = row(TR("State Save", "ステートセーブ"), NULL);
	row_value(ry, x + P(210), bx - P(20), TR("Ten slots: the whole machine as it is now", "10スロット：いまのマシンの状態をまるごと保存"), C_CAP);
	if (button(bx, ry + (P(ROW_H) - P(BTN_H)) / 2, P(120), P(BTN_H), TR("Open\xe2\x80\xa6", "開く\xe2\x80\xa6"), B_PLAIN)) {
		post(A_STATE, 0);
	}
	if (phys) {
		ry = row(TR("[FDD Link] Image from FDD", "[FDD Link]FDDからイメージ作成"), NULL);
		row_value(ry, x + P(260), bx - P(20), TR("The disk in a drive as an HDM image", "ドライブのディスクをHDMイメージにする"), C_CAP);
		if (button(bx, ry + (P(ROW_H) - P(BTN_H)) / 2, P(120), P(BTN_H), TR("Start\xe2\x80\xa6", "開始\xe2\x80\xa6"), B_PLAIN)) {
			post(A_FDD_IMAGE, 0);
		}
	}

	heading(x, y + P(30) + P(ROW_H) * (2 + phys) + P(28), "USB");
	group_begin(x, y + P(30) + P(ROW_H) * (2 + phys) + P(58), w, phys ? 3 : 2);
	ry = row(TR("SD Card Reader", "SDカードリーダー"), NULL);
	row_value(ry, x + P(260), bx - P(20), TR("The whole card as a USB disk on the PC", "カード全体をPCのUSBディスクにする"), C_CAP);
	if (button(bx, ry + (P(ROW_H) - P(BTN_H)) / 2, P(120), P(BTN_H), TR("Start\xe2\x80\xa6", "開始\xe2\x80\xa6"), B_PLAIN)) {
		post(A_USB_SD, 0);
	}
	ry = row(TR("Disk Image Reader", "ディスクイメージリーダー"), NULL);
	row_value(ry, x + P(260), bx - P(20), TR("The files inside a disk image as a USB disk", "ディスクイメージの中のファイルをUSBディスクにする"), C_CAP);
	if (button(bx, ry + (P(ROW_H) - P(BTN_H)) / 2, P(120), P(BTN_H), TR("Start\xe2\x80\xa6", "開始\xe2\x80\xa6"), B_PLAIN)) {
		post(A_USB_IMAGE, 0);
	}
	if (phys) {
		ry = row(TR("FDD Link", "FDD Link"), NULL);
		row_value(ry, x + P(260), bx - P(20), TR("The real floppy drives for an emulator on the PC", "実FDDをPCのエミュレータから使う"), C_CAP);
		if (button(bx, ry + (P(ROW_H) - P(BTN_H)) / 2, P(120), P(BTN_H), TR("Start\xe2\x80\xa6", "開始\xe2\x80\xa6"), B_PLAIN)) {
			post(A_FDD_LINK, 0);
		}
	}
}

/* the program, who made it and under what license, and what it carries of others' and under theirs */
static void page_about(int x, int y, int w)
{
	static const char *const item[][2][2] = {
		{ { "Compatible BIOS", "互換BIOS" },
		  { "Written for this program; no NEC code or data", "本ソフトのために新規作成。NECのコード・データを含みません" } },
		{ { "Built-in font", "内蔵フォント" },
		  { "Shinonome fonts: public domain", "東雲フォント：パブリックドメイン" } },
		{ { "Menu font", "メニューフォント" },
		  { "M+ FONTS, Copyright 2016 The M+ Project Authors: SIL OFL 1.1", "M+ FONTS, Copyright 2016 The M+ Project Authors：SIL OFL 1.1" } },
		{ { "stb_truetype, stb_image_write", "stb_truetype, stb_image_write" },
		  { "Sean Barrett: public domain / MIT", "Sean Barrett：パブリックドメイン / MIT" } },
		{ { "FM sound enhancement", "FM音源エンハンス" },
		  { "VSCO 2 Community Edition: CC0 1.0", "VSCO 2 Community Edition：CC0 1.0" } },
		{ { "Operating system", "OS" },
		  { "Linux, BusyBox, BlueZ, ALSA and others: their own licenses (GPL-2.0 etc.)",
		    "Linux、BusyBox、BlueZ、ALSAほか：それぞれのライセンス（GPL-2.0など）" } },
	};
	const int n = (int)(sizeof(item) / sizeof(item[0])), ih = P(40), vx = x + P(330);
	int ry, i, gy;

	heading(x, y, TR("APPLICATION", "アプリ"));
	group_begin(x, y + P(30), w, 3);
	ry = row("98Pi Zero2W", NULL);
	row_value(ry, vx, x + w - P(20), TR("Version " PC98PI_ZERO2W_VERSION, "バージョン " PC98PI_ZERO2W_VERSION), C_DIM);
	ry = row(TR("Copyright", "著作権"), NULL);
	row_value(ry, vx, x + w - P(20), "Copyright (c) mochimochi-man / Uh", C_DIM);
	ry = row(TR("License", "ライセンス"), NULL);
	row_value(ry, vx, x + w - P(20), "MIT License", C_DIM);

	gy = y + P(30) + P(ROW_H) * 3 + P(28);
	heading(x, gy, TR("BUILT IN", "内蔵しているもの"));
	gy += P(30);
	gfx_round(&U.s, x, gy, w, ih * n, P(10), C_GROUP);
	for (i = 0; i < n; i++) {
		const int ty = gy + i * ih + (ih - gfx_line_height(P(F_SMALL))) / 2, vw = gfx_text_width(item[i][1][s_lang], P(F_SMALL), FONT_REGULAR);
		const int room = x + w - P(20) - vx;

		if (i) {
			gfx_fill(&U.s, x + P(20), gy + i * ih, w - P(20), 1, C_LINE);
		}
		gfx_text(&U.s, x + P(20), ty, item[i][0][s_lang], P(F_SMALL), FONT_REGULAR, C_TEXT, vx - x - P(30));
		gfx_text(&U.s, vw > room ? vx : x + w - P(20) - vw, ty, item[i][1][s_lang], P(F_SMALL), FONT_REGULAR, C_DIM, room);
	}
	gfx_text(&U.s, x, gy + ih * n + P(16), TR("PC-9801 is a registered trademark of NEC Corporation. This program has no connection with NEC.",
		 "PC-9801は日本電気株式会社の登録商標です。本ソフトは日本電気株式会社とは関係ありません。"), P(F_SMALL), FONT_REGULAR, C_CAP, w);
}

static int window_layer(void *ctx)
{
	const char *const pages[PG_COUNT] = { TR("Disks", "ディスク"), TR("System", "システム"), TR("Display", "表示"), TR("Sound", "サウンド"), "Bluetooth", TR("Tools", "ツール"),
					      TR("About", "About") };
	const int w = P(WIN_W), h = P(WIN_H), x = (U.s.w - w) / 2, y = (U.s.h - h) / 2;
	const int cx = x + P(SIDE_W) + P(PAD), cy = y + P(TITLE_H) + P(24), cw = w - P(SIDE_W) - 2 * P(PAD);
	int i, focused, hot, gid, tx, by;

	(void)ctx;
	U.wx = x;
	U.wy = y;
	gfx_round(&U.s, x - 1, y - 1, w + 2, h + 2, P(15), C_EDGE);
	gfx_round(&U.s, x, y, w, h, P(14), C_WIN);
	/* the side: the corners on the left stay round */
	gfx_round(&U.s, x, y, P(SIDE_W) + P(14), h, P(14), C_SIDE);
	gfx_fill(&U.s, x + P(SIDE_W), y, P(14), h, C_WIN);
	gfx_fill(&U.s, x + P(SIDE_W), y, 1, h, C_EDGE);

	tx = gfx_text(&U.s, x + P(PAD), y + P(20), "98Pi Zero2W", P(F_TITLE), FONT_MEDIUM, C_TEXT, 0);
	gfx_text(&U.s, tx + P(10), y + P(25), "v" PC98PI_ZERO2W_VERSION, P(F_SMALL), FONT_REGULAR, C_CAP, 0);

	for (i = 0; i < PG_COUNT; i++) {
		const int ix = x + P(12), iy = y + P(TITLE_H) + P(12) + i * P(50), iw = P(SIDE_W) - P(24), ih = P(44);

		gid = widget(ix, iy, iw, ih, &focused, &hot);
		if (clicked(gid, hot) || (focused && (U.key == K_RET || U.key == K_SPACE || is_right(U.key)))) {
			if (focused && is_right(U.key)) {		/* into the page */
				U.layer[U.cur].focus = PG_COUNT;
				U.layer[U.cur].col_x = 0;
			}
			s_page = i;
			U.key = -1;
			U.dirty = 1;
		}
		else if (focused && i != s_page) {			/* up / down along the side: the page follows */
			s_page = i;
			U.dirty = 1;
		}
		if (i == s_page) {
			gfx_round(&U.s, ix, iy, iw, ih, P(8), C_SEL);
			gfx_round(&U.s, ix, iy + P(10), P(4), ih - P(20), P(2), C_ACCENT);
		}
		else if (hot) {
			gfx_round(&U.s, ix, iy, iw, ih, P(8), C_GROUP);
		}
		gfx_text(&U.s, ix + P(20), iy + (ih - gfx_line_height(P(F_BODY))) / 2, pages[i], P(F_BODY), (i == s_page) ? FONT_MEDIUM : FONT_REGULAR,
			 (i == s_page) ? C_TEXT : C_DIM, 0);
		focus_ring(ix, iy, iw, ih, P(8), focused);
	}

	gfx_text(&U.s, cx, y + P(18), pages[s_page], P(F_TITLE) + P(2), FONT_MEDIUM, C_TEXT, 0);
	gfx_clip(&U.s, x + P(SIDE_W) + 1, y + P(TITLE_H), w - P(SIDE_W) - 1, h - P(TITLE_H) - P(FOOT_H));
	switch (s_page) {
	case PG_DISKS: page_disks(cx, cy, cw); break;
	case PG_SYSTEM: page_system(cx, cy, cw); break;
	case PG_DISPLAY: page_display(cx, cy, cw); break;
	case PG_SOUND: page_sound(cx, cy, cw); break;
	case PG_BLUETOOTH: page_bluetooth(cx, cy, cw); break;
	case PG_TOOLS: page_tools(cx, cy, cw); break;
	default: page_about(cx, cy, cw); break;
	}
	gfx_unclip(&U.s);

	/* along the bottom: what ends the session */
	by = y + h - P(FOOT_H);
	gfx_fill(&U.s, x + P(SIDE_W) + 1, by, w - P(SIDE_W) - 1, 1, C_EDGE);
	by += (P(FOOT_H) - P(BTN_H)) / 2;
	gfx_text(&U.s, cx, by + (P(BTN_H) - gfx_line_height(P(F_SMALL))) / 2, TR("F12 opens and closes this window", "F12でこのウィンドウを開閉"), P(F_SMALL), FONT_REGULAR, C_CAP, 0);
	U.layer[0].foot = U.layer[0].count;	/* Close, the first drawn of them: where down from any page lands */
	if (button(x + w - P(PAD) - P(130), by, P(130), P(BTN_H), TR("Close", "閉じる"), B_PRIMARY) || (U.input && U.key == K_ESC)) {
		s_result = MENU_CLOSED;
	}
	if (button(x + w - P(PAD) - P(130) - P(12) - P(130), by, P(130), P(BTN_H), TR("Reset", "リセット"), B_PLAIN)) {
		post(A_RESET, 0);
	}
	if (button(x + w - P(PAD) - P(130) - 2 * P(12) - P(130) - P(140), by, P(140), P(BTN_H), TR("Power Off", "電源オフ"), B_PLAIN)) {
		post(A_POWEROFF, 0);
	}
	U.layer[0].side = PG_COUNT;		/* the side list: its items are the window's first widgets */
	U.layer[0].home = s_page;
	return 0;
}

static void do_action(int act, int arg)
{
	switch (act) {
	case A_CHOOSE_IMAGE:
		choose_image(arg);
		break;
	case A_EJECT:
		if (arg != DRV_HDD) {
			apply_image(arg, NULL);
		}
		else if (confirm(TR("Eject the hard disk?", "ハードディスクを取り出しますか？"), TR("The machine restarts without it.", "ハードディスクなしでマシンが再起動します。"), TR("Eject and Reset", "取り出してリセット"), 1)) {
			apply_image(arg, NULL);
			s_result = MENU_RESET;
		}
		break;
	case A_NEW_DISK:
		new_disk();
		break;
	case A_FDD_IMAGE:
		fdd_image_make();
		break;
	case A_CHOOSE_ROM:
		choose_rom(arg);
		break;
	case A_SCREENSHOT:
		screenshot();
		break;
	case A_STATE:
		if (state_dialog()) {
			s_result = MENU_STATE_LOADED;
		}
		break;
	case A_BT_ADD:
		bt_add();
		s_bt_next = 0;
		break;
	case A_BT_REMOVE:
		if (arg < s_bt_count && confirm(TR("Remove the device?", "デバイスを削除しますか？"), TR("It has to be paired again to be used.", "使うにはもう一度ペアリングが必要です。"), TR("Remove", "削除"), 1)) {
			U.p->bt_remove(s_bt[arg].addr);
			s_bt_next = 0;
		}
		break;
	case A_RESET:
		if (confirm(TR("Reset the machine?", "マシンをリセットしますか？"), TR("The settings are saved and the machine starts again.", "設定を保存してマシンを再起動します。"), TR("Reset", "リセット"), 0)) {
			s_result = MENU_RESET;
		}
		break;
	case A_POWEROFF:
		if (confirm(TR("Power off?", "電源を切りますか？"), TR("Wait for the screen to go dark before unplugging.", "画面が消えてから電源を抜いてください。"), TR("Power Off", "電源オフ"), 0)) {
			s_result = MENU_POWEROFF;
		}
		break;
	case A_USB_SD:
		if (confirm(TR("SD Card Reader Mode?", "SDカードリーダーモードにしますか？"), TR("The machine stops and the card goes to the PC.", "マシンを止めて、カードをPCにつなぎます。"), TR("Start", "開始"), 0)) {
			s_result = MENU_USB_SD;
		}
		break;
	case A_FDD_LINK:
		if (confirm(TR("FDD Link?", "FDD Linkにしますか？"), TR("The machine stops and the real drives go to the PC.", "マシンを止めて、実FDDをPCにつなぎます。"), TR("Start", "開始"), 0)) {
			s_result = MENU_FDD_LINK;
		}
		break;
	case A_USB_IMAGE: {
		const int d = run_layer(drive_pick_layer, NULL);

		if (d >= 1 && d <= 3) {
			g_menu_usb_drive = d - 1;
			s_result = MENU_USB_IMAGE;
		}
		break;
	}
	default:
		break;
	}
	U.dirty = 1;
}

/* ---- */
void menu_save_settings(void)
{
	settings_set_int("multiple", (int)g_settings.clock_mul);
	settings_set_int("clkbase8", g_settings.base_clock == CLK_BASE8);
	settings_set_int("cpumode", g_cpu_mode);
	settings_set_int("line200", g_line200);
	settings_set_int("mousespeed", g_mouse_speed);
	settings_set_int("soundfx", audio_get_fx());
	if (U.p) {
		settings_set_int("scaler", U.p->scale());
		settings_set_int("volume", U.p->volume());
		settings_set_int("lamps", U.p->lamps());
		settings_set_int("uisize", s_ui_size);
		settings_set_int("lang", s_lang);
		settings_set_int("gdcclock", g_settings.gdc_clock);
	}
	settings_set("biosfile", g_bios_file);
	settings_set("fontfile", g_font_file);
	settings_set("fdd0", g_settings.fdd_image[0]);
	settings_set("fdd1", g_settings.fdd_image[1]);
	settings_set("hdd", g_settings.hdd_image[0]);
	settings_set("cd", g_settings.cd_image);
	settings_save();
}

/* why a reader mode could not start (usb_reader.c says it in English), in the window's language */
static const char *why_text(const char *why)
{
	static const char *const tr[][2] = {
		{ "This system has no USB device support.", "このシステムはUSBデバイス機能に対応していません。" },
		{ "The USB port cannot work as a device.", "USBポートをデバイスとして使えません。" },
		{ "The card is in use and cannot be handed over.", "カードが使用中のため渡せません。" },
		{ "The USB disk could not be set up.", "USBディスクを準備できませんでした。" },
		{ "The USB function cannot be set up.", "USB機能を準備できませんでした。" },
		{ "Not a floppy image.", "フロッピーイメージではありません。" },
		{ "Out of memory.", "メモリが足りません。" },
		{ "The image cannot be read.", "イメージを読めません。" },
		{ "The NFD track table is damaged.", "NFDのトラック表が壊れています。" },
		{ "Unknown floppy image format.", "知らない形式のフロッピーイメージです。" },
		{ "Not an NHD hard disk image.", "NHDのハードディスクイメージではありません。" },
		{ "The NHD header is not usable.", "NHDのヘッダーが使えません。" },
		{ "There is no DOS volume in the image.", "イメージにDOSのボリュームがありません。" },
		{ "The image cannot be opened.", "イメージを開けません。" },
		{ "No floppy drive is connected.", "フロッピードライブがつながっていません。" },
	};
	size_t i;

	for (i = 0; s_lang && i < sizeof(tr) / sizeof(tr[0]); i++) {
		if (!strcmp(why, tr[i][0])) {
			return tr[i][1];
		}
	}
	return why;
}

/* ---- Disk Image Reader Mode: which drive's image ---- */
static int drive_pick_layer(void *ctx)
{
	static const char *const names[3] = { "FDD1", "FDD2", "HDD" };
	const int w = P(640), h = P(150) + P(ROW_H) * 3 + P(BTN_H);
	int x, y, i, result = 0;

	(void)ctx;
	dialog_box(w, h, TR("Disk Image Reader Mode", "ディスクイメージリーダーモード"), &x, &y);
	gfx_text(&U.s, x + P(PAD), y + P(66), TR("The machine stops and the files of this image go to the PC:", "マシンを止めて、このイメージの中のファイルをPCにつなぎます："), P(F_SMALL), FONT_REGULAR, C_DIM,
		 w - 2 * P(PAD));
	for (i = 0; i < 3; i++) {
		const char *f = (i == 2) ? (const char *)g_settings.hdd_image[0] : (const char *)g_settings.fdd_image[i];
		const int ry = y + P(100) + i * P(ROW_H), bx = x + w - P(PAD) - P(120), image = f[0] && !fdd_phys_is(f);

		gfx_text(&U.s, x + P(PAD), ry + (P(ROW_H) - gfx_line_height(P(F_BODY))) / 2, names[i], P(F_BODY), FONT_REGULAR, C_TEXT, 0);
		gfx_text(&U.s, x + P(PAD) + P(90), ry + (P(ROW_H) - gfx_line_height(P(F_BODY))) / 2, f[0] ? disk_label(f) : TR("Empty", "なし"), P(F_BODY),
			 FONT_REGULAR, f[0] ? C_DIM : C_CAP, bx - x - P(PAD) - P(110));
		if (button(bx, ry + (P(ROW_H) - P(BTN_H)) / 2, P(120), P(BTN_H), TR("Start", "開始"), image ? B_PRIMARY : B_OFF) && image) {
			result = i + 1;
		}
	}
	if (button(x + w - P(PAD) - P(120), y + h - P(PAD) - P(BTN_H), P(120), P(BTN_H), TR("Cancel", "キャンセル"), B_PLAIN) || (U.input && U.key == K_ESC)) {
		result = 4;
	}
	return result;
}

/* ---- SD Card Reader Mode ---- */
typedef struct {
	const char *why;		/* it could not start: the reason */
	int	(*ejected)(void);
	int	image;			/* Disk Image Reader Mode */
} Reader;

static int reader_layer(void *ctx)
{
	Reader *r = (Reader *)ctx;
	const int w = P(640), h = P(250);
	int x, y;

	dialog_box(w, h, (r->image == 2) ? TR("FDD Link", "FDD Link") : r->image ? TR("Disk Image Reader Mode", "ディスクイメージリーダーモード") : TR("SD Card Reader Mode", "SDカードリーダーモード"), &x, &y);
	if (r->why) {
		gfx_text(&U.s, x + P(PAD), y + P(76), why_text(r->why), P(F_BODY), FONT_REGULAR, C_DANGER, w - 2 * P(PAD));
		if (button(x + w - P(PAD) - P(150), y + h - P(PAD) - P(BTN_H), P(150), P(BTN_H), TR("Back", "戻る"), B_PRIMARY) ||
		    (U.input && (U.key == K_ESC || U.key == K_RET))) {
			return 1;
		}
		return 0;
	}
	if (r->image == 2) {
		gfx_text(&U.s, x + P(PAD), y + P(76), TR("The real floppy drives are on the USB port for the emulator on the PC.", "実FDDをUSB経由でPCのエミュレータにつないでいます。"),
			 P(F_BODY), FONT_REGULAR, C_TEXT, w - 2 * P(PAD));
		gfx_text(&U.s, x + P(PAD), y + P(110), TR("Quit the emulator on the PC to go back to the machine.", "PCのエミュレータを終了するとマシンに戻ります。"), P(F_BODY), FONT_REGULAR, C_DIM, w - 2 * P(PAD));
	}
	else {
		gfx_text(&U.s, x + P(PAD), y + P(76), r->image ? TR("The files of the image are on the USB port as a disk.", "イメージの中のファイルをUSBディスクとして接続しています。") : TR("The card is on the USB port as a disk.", "カードをUSBディスクとして接続しています。"),
			 P(F_BODY), FONT_REGULAR, C_TEXT, w - 2 * P(PAD));
		gfx_text(&U.s, x + P(PAD), y + P(110), TR("Eject it on the PC to go back to the machine.", "PC側で取り出すとマシンに戻ります。"), P(F_BODY), FONT_REGULAR, C_DIM, w - 2 * P(PAD));
	}
	if (r->ejected()) {
		return 1;
	}
	if (button(x + w - P(PAD) - P(220), y + h - P(PAD) - P(BTN_H), P(220), P(BTN_H), TR("Back to the Machine", "マシンに戻る"), B_PLAIN)) {
		return 2;
	}
	return 0;
}

void menu_usb_reader(const MenuPlatform *p, int image, const char *(*start)(void), int (*ejected)(void), void (*stop)(void))
{
	Reader r;
	MenuInput in;

	gfx_init();
	memset(&U, 0, sizeof(U));
	U.p = p;
	s_ui_size = settings_get_int("uisize", 0, 0, 2);
	s_lang = settings_get_int("lang", 0, 0, 1);
	ui_scale();
	U.held = -1;
	U.press_id = U.drag_id = -1;
	U.key = -1;
	memset(&in, 0, sizeof(in));
	p->poll(&in, 0);
	U.mx = in.mouse_x;
	U.my = in.mouse_y;
	r.ejected = ejected;
	r.why = NULL;
	r.image = image;
	U.watch = ejected;
	notice((image == 2) ? TR("Connecting the drives\xe2\x80\xa6", "ドライブを接続しています\xe2\x80\xa6") : TR("Handing the card over\xe2\x80\xa6", "カードを渡しています\xe2\x80\xa6"), 0);
	r.why = start();
	/* going back without the PC's eject: the PC may still have writes to make, so it is asked first */
	/* (the FDD Link answers a write only once it is on the disk: nothing is left half done) */
	while (run_layer(reader_layer, &r) == 2 && !U.quit && image != 2 &&
	       !confirm(TR("Back without ejecting?", "取り出さずに戻りますか？"), TR("Eject it on the PC first, or what it was writing may be lost.", "先にPC側で取り出してください。書き込み中のデータが失われることがあります。"), TR("Go Back", "戻る"), 1)) {
	}
	if (r.why == NULL) {
		notice((image == 2) ? TR("Taking the drives back\xe2\x80\xa6", "ドライブを戻しています\xe2\x80\xa6") : TR("Taking the card back\xe2\x80\xa6", "カードを戻しています\xe2\x80\xa6"), 0);
		stop();
	}
}

int menu_run(const MenuPlatform *p)
{
	MenuInput in;

	gfx_init();
	memset(&U, 0, sizeof(U));
	U.p = p;
	s_ui_size = settings_get_int("uisize", 0, 0, 2);
	s_lang = settings_get_int("lang", 0, 0, 1);
	if (s_gdc_boot < 0) {
		s_gdc_boot = g_settings.gdc_clock;
	}
	ui_scale();
	U.held = -1;
	U.press_id = U.drag_id = -1;
	U.key = -1;
	s_result = -1;
	s_bt_next = 0;
	memset(&in, 0, sizeof(in));
	p->poll(&in, 0);			/* what was typed into the machine is not for the window */
	U.mx = in.mouse_x;
	U.my = in.mouse_y;
	U.layer[0].fn = window_layer;
	U.layer[0].focus = s_focus >= 0 ? s_focus : s_page;
	U.kbd = s_kbd;				/* the focus shown as it was, if the keyboard was in use */
	U.layer[0].col_x = 0;
	U.layer[0].side = PG_COUNT;
	U.layer[0].home = s_page;
	U.layer[0].foot = -1;
	U.depth = 1;
	U.dirty = 1;
	U.in_menu = 1;
	while (s_result < 0) {
		frame();
		if (U.quit) {
			s_result = U.link ? MENU_FDD_LINK : MENU_CLOSED;
			break;
		}
		if (U.act) {
			const int act = U.act;

			U.act = A_NONE;
			do_action(act, U.act_arg);
		}
	}
	if (U.layer[0].foot < 0 || U.layer[0].focus < U.layer[0].foot) {
		s_focus = U.layer[0].focus;	/* not Close, Reset or Power Off: what the window was closed with */
	}
	s_kbd = U.kbd;
	menu_save_settings();
	return s_result;
}
