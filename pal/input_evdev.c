/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * input_evdev.c - keyboards, mice and game pads, read from /dev/input/event* (USB and Bluetooth devices arrive the
 * same way). One thread watches every device and the directory itself, so devices can come and go. */
#include <compiler.h>
#include <host.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/input.h>
#include "pal.h"

#define MAX_DEV		16
#define KQ_LEN		256		/* power of two */
#define NOKEY		0xff
#define AXIS_DEAD	0x3000		/* of +-0x8000 after scaling */

typedef struct {
	int	fd;
	char	name[32];		/* eventN */
	UINT8	pad;			/* a game pad: its state is in dirs / btns */
	UINT8	kbd;			/* a keyboard (counted in s_kbds) */
	char	addr[18];		/* a keyboard's Bluetooth address ("AA:BB:..", "" when not Bluetooth) */
	UINT8	dirs, btns;		/* pressed: bit 0 up, 1 down, 2 left, 3 right; bit 0 trigger 1, bit 1 trigger 2 */
	UINT8	hat;			/* the same four bits, from the hat */
	SINT32	amin[2], amax[2];	/* the stick's range */
} Dev;

static Dev s_dev[MAX_DEV];
static pthread_t s_thread;
static volatile int s_quit;
static int s_kbds;			/* keyboards open now (read by bt.c's thread) */
static pthread_mutex_t s_kbd_mx = PTHREAD_MUTEX_INITIALIZER;	/* the keyboards' kbd and addr, for that thread */
static int s_inotify = -1;

/* keys for the machine, from the input thread to the emulation thread */
static UINT16 s_kq[KQ_LEN];
static volatile UINT s_kq_w, s_kq_r;

static volatile int s_mouse_dx, s_mouse_dy, s_wheel, s_presses;
static volatile UINT8 s_mouse_btn = 0xa0;	/* as the 8255 reads them: active low, 80h left, 20h right */
static volatile int s_mouse_pct = 100;		/* the machine's mouse moves this many percent of the host's */
static int s_rem_x, s_rem_y;			/* what a scaled move left over (hundredths of a count), for the next one */
static volatile UINT8 s_pad = 0xff;
static volatile int s_menu_req;
static int s_keylog;			/* PC98_KEYLOG=1: every key event and what went to the machine, on stderr (diagnosis) */

static UINT8 s_map[KEY_MAX + 1];		/* Linux key code -> PC-98 key number */
static UINT8 s_held[0x80];			/* how many host keys hold a PC-98 key down (both shifts are one key) */

/* ---- the key table ---- */
static void map_init(void)
{
	static const struct { UINT16 key; UINT8 nkey; } t[] = {
		{ KEY_ESC, 0x00 }, { KEY_1, 0x01 }, { KEY_2, 0x02 }, { KEY_3, 0x03 }, { KEY_4, 0x04 }, { KEY_5, 0x05 },
		{ KEY_6, 0x06 }, { KEY_7, 0x07 }, { KEY_8, 0x08 }, { KEY_9, 0x09 }, { KEY_0, 0x0a },
		{ KEY_MINUS, 0x0b },
		/* the symbol keys by their place on a Japanese keyboard */
		{ KEY_EQUAL, 0x0c },		/* ^ */
		{ KEY_YEN, 0x0d },		/* yen */
		{ KEY_BACKSPACE, 0x0e }, { KEY_TAB, 0x0f },
		{ KEY_Q, 0x10 }, { KEY_W, 0x11 }, { KEY_E, 0x12 }, { KEY_R, 0x13 }, { KEY_T, 0x14 }, { KEY_Y, 0x15 },
		{ KEY_U, 0x16 }, { KEY_I, 0x17 }, { KEY_O, 0x18 }, { KEY_P, 0x19 },
		{ KEY_LEFTBRACE, 0x1a },	/* @ */
		{ KEY_RIGHTBRACE, 0x1b },	/* [ */
		{ KEY_ENTER, 0x1c },
		{ KEY_A, 0x1d }, { KEY_S, 0x1e }, { KEY_D, 0x1f }, { KEY_F, 0x20 }, { KEY_G, 0x21 }, { KEY_H, 0x22 },
		{ KEY_J, 0x23 }, { KEY_K, 0x24 }, { KEY_L, 0x25 },
		{ KEY_SEMICOLON, 0x26 },
		{ KEY_APOSTROPHE, 0x27 },	/* : */
		{ KEY_BACKSLASH, 0x28 },	/* ] */
		{ KEY_Z, 0x29 }, { KEY_X, 0x2a }, { KEY_C, 0x2b }, { KEY_V, 0x2c }, { KEY_B, 0x2d }, { KEY_N, 0x2e },
		{ KEY_M, 0x2f }, { KEY_COMMA, 0x30 }, { KEY_DOT, 0x31 }, { KEY_SLASH, 0x32 },
		{ KEY_RO, 0x33 },		/* _ */
		{ KEY_SPACE, 0x34 },
		{ KEY_HENKAN, 0x35 },		/* XFER */
		{ KEY_PAGEUP, 0x36 },		/* ROLL UP */
		{ KEY_PAGEDOWN, 0x37 },		/* ROLL DOWN */
		{ KEY_INSERT, 0x38 }, { KEY_DELETE, 0x39 },
		{ KEY_UP, 0x3a }, { KEY_LEFT, 0x3b }, { KEY_RIGHT, 0x3c }, { KEY_DOWN, 0x3d },
		{ KEY_HOME, 0x3e },		/* HOME CLR */
		{ KEY_END, 0x3f },		/* HELP */
		{ KEY_KPMINUS, 0x40 }, { KEY_KPSLASH, 0x41 }, { KEY_KP7, 0x42 }, { KEY_KP8, 0x43 }, { KEY_KP9, 0x44 },
		{ KEY_KPASTERISK, 0x45 }, { KEY_KP4, 0x46 }, { KEY_KP5, 0x47 }, { KEY_KP6, 0x48 }, { KEY_KPPLUS, 0x49 },
		{ KEY_KP1, 0x4a }, { KEY_KP2, 0x4b }, { KEY_KP3, 0x4c }, { KEY_KP0, 0x4e }, { KEY_KPDOT, 0x50 },
		{ KEY_KPENTER, 0x1c },
		{ KEY_MUHENKAN, 0x51 },		/* NFER */
		{ KEY_SCROLLLOCK, 0x60 },	/* STOP */
		{ KEY_SYSRQ, 0x61 },		/* COPY */
		{ KEY_F1, 0x62 }, { KEY_F2, 0x63 }, { KEY_F3, 0x64 }, { KEY_F4, 0x65 }, { KEY_F5, 0x66 },
		{ KEY_F6, 0x67 }, { KEY_F7, 0x68 }, { KEY_F8, 0x69 }, { KEY_F9, 0x6a }, { KEY_F10, 0x6b },
		{ KEY_LEFTSHIFT, 0x70 }, { KEY_RIGHTSHIFT, 0x70 },
		{ KEY_CAPSLOCK, 0x71 },
		{ KEY_KATAKANAHIRAGANA, 0x72 },	/* KANA */
		{ KEY_LEFTALT, 0x73 }, { KEY_RIGHTALT, 0x73 },		/* GRPH */
		{ KEY_LEFTCTRL, 0x74 }, { KEY_RIGHTCTRL, 0x74 },
	};
	UINT i;

	memset(s_map, NOKEY, sizeof(s_map));
	for (i = 0; i < (UINT)NELEMENTS(t); i++) {
		s_map[t[i].key] = t[i].nkey;
	}
}

static void kq_push(UINT nkey, int down)
{
	const UINT w = s_kq_w;

	if (((w + 1) & (KQ_LEN - 1)) == s_kq_r) {
		return;				/* full: the key is lost */
	}
	s_kq[w] = (UINT16)(nkey | (down ? 0x100 : 0));
	__atomic_store_n(&s_kq_w, (w + 1) & (KQ_LEN - 1), __ATOMIC_RELEASE);
}

/* the next key for the machine: 1 and *nkey, *down, or 0 when there is none */
int pal_input_pop(UINT *nkey, int *down)
{
	const UINT r = s_kq_r;
	UINT16 v;

	if (r == __atomic_load_n(&s_kq_w, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	v = s_kq[r];
	s_kq_r = (r + 1) & (KQ_LEN - 1);
	*nkey = v & 0xff;
	*down = (v >> 8) & 1;
	return 1;
}

/* Pause, F11, F12 or the mouse's middle button was pressed: the menu (1 once per press) */
int pal_input_menu_request(void)
{
	return __atomic_exchange_n(&s_menu_req, 0, __ATOMIC_ACQ_REL);
}

UINT8 host_mouse(SINT16 *dx, SINT16 *dy)
{
	int x = __atomic_exchange_n(&s_mouse_dx, 0, __ATOMIC_ACQ_REL), y = __atomic_exchange_n(&s_mouse_dy, 0, __ATOMIC_ACQ_REL);
	const int pct = s_mouse_pct;

	if (pct != 100) {
		x = x * pct + s_rem_x;
		y = y * pct + s_rem_y;
		s_rem_x = x % 100;
		s_rem_y = y % 100;
		x /= 100;
		y /= 100;
	}
	*dx = (SINT16)((x > 32767) ? 32767 : (x < -32768) ? -32768 : x);
	*dy = (SINT16)((y > 32767) ? 32767 : (y < -32768) ? -32768 : y);
	return s_mouse_btn;
}

void pal_input_set_mouse_speed(int percent)
{
	s_mouse_pct = (percent < 10) ? 10 : (percent > 400) ? 400 : percent;
}

/* the mouse for the settings window: movement and wheel since the last call, the buttons as they are, and how
 * often the left one went down since the last call (a click shorter than the caller's frame is still a click) */
void pal_input_pointer(int *dx, int *dy, int *buttons, int *wheel, int *presses)
{
	*presses = __atomic_exchange_n(&s_presses, 0, __ATOMIC_ACQ_REL);
	*dx = __atomic_exchange_n(&s_mouse_dx, 0, __ATOMIC_ACQ_REL);
	*dy = __atomic_exchange_n(&s_mouse_dy, 0, __ATOMIC_ACQ_REL);
	*wheel = __atomic_exchange_n(&s_wheel, 0, __ATOMIC_ACQ_REL);
	*buttons = ((s_mouse_btn & 0x80) ? 0 : 1) | ((s_mouse_btn & 0x20) ? 0 : 2);
}

/* the keys typed and not taken yet are dropped, and no key counts as held (their releases went elsewhere) */
void pal_input_flush(void)
{
	s_kq_r = __atomic_load_n(&s_kq_w, __ATOMIC_ACQUIRE);
	memset(s_held, 0, sizeof(s_held));
	s_menu_req = 0;
}

UINT8 host_joypad(void)
{
	return s_pad;
}

/* ---- devices ---- */
#define TEST_BIT(a, n)	(((a)[(n) / 8] >> ((n) % 8)) & 1)

static void pad_update(void)
{
	UINT8 v = 0;
	int i;

	for (i = 0; i < MAX_DEV; i++) {
		if (s_dev[i].fd >= 0 && s_dev[i].pad) {
			v |= (UINT8)(s_dev[i].dirs | s_dev[i].hat | (s_dev[i].btns << 4));
		}
	}
	s_pad = (UINT8)~v;
}

static void dev_close(Dev *d)
{
	if (d->fd >= 0) {
		close(d->fd);
		d->fd = -1;
		if (d->pad) {
			pad_update();
		}
		if (d->kbd) {
			pthread_mutex_lock(&s_kbd_mx);
			d->kbd = 0;
			s_kbds--;
			pthread_mutex_unlock(&s_kbd_mx);
		}
	}
}

/* keyboards there now, USB or Bluetooth (letters and the space bar: not the HDMI remote's keys); the Bluetooth
 * address of each of the first max ("" when it is not a Bluetooth device) */
int pal_input_keyboards(char (*addr)[18], int max)
{
	int i, n = 0, all;

	pthread_mutex_lock(&s_kbd_mx);
	all = s_kbds;
	for (i = 0; i < MAX_DEV && n < max; i++) {
		if (s_dev[i].kbd) {
			memcpy(addr[n++], s_dev[i].addr, sizeof(addr[0]));
		}
	}
	pthread_mutex_unlock(&s_kbd_mx);
	return all;
}

static void dev_open(const char *name)
{
	UINT8 evbits[EV_MAX / 8 + 1] = { 0 }, keybits[KEY_MAX / 8 + 1] = { 0 }, absbits[ABS_MAX / 8 + 1] = { 0 };
	char path[64];
	Dev *d = NULL;
	int i, fd;

	if (strncmp(name, "event", 5)) {
		return;
	}
	for (i = 0; i < MAX_DEV; i++) {
		if (s_dev[i].fd >= 0 && !strcmp(s_dev[i].name, name)) {
			return;
		}
		if (s_dev[i].fd < 0 && d == NULL) {
			d = &s_dev[i];
		}
	}
	if (d == NULL) {
		return;
	}
	snprintf(path, sizeof(path), "/dev/input/%s", name);
	fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		return;
	}
	ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits);
	ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits);
	ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits);
	if (!TEST_BIT(evbits, EV_KEY)) {
		close(fd);
		return;
	}
	memset(d, 0, sizeof(*d));
	d->fd = fd;
	snprintf(d->name, sizeof(d->name), "%s", name);
	if (TEST_BIT(keybits, BTN_GAMEPAD) || TEST_BIT(keybits, BTN_JOYSTICK)) {
		d->pad = 1;
		for (i = 0; i < 2; i++) {
			struct input_absinfo ai;

			d->amin[i] = -32768;
			d->amax[i] = 32767;
			if (TEST_BIT(absbits, ABS_X + i) && ioctl(fd, EVIOCGABS(ABS_X + i), &ai) == 0 && ai.maximum > ai.minimum) {
				d->amin[i] = ai.minimum;
				d->amax[i] = ai.maximum;
			}
		}
	}
	if (TEST_BIT(keybits, KEY_A) && TEST_BIT(keybits, KEY_Z) && TEST_BIT(keybits, KEY_SPACE)) {
		struct input_id id;
		char uniq[32] = { 0 }, addr[18] = { 0 };

		/* a Bluetooth device's input carries its address: bt.c asks what kind of device that is (some mice
		 * bring a keyboard input of their own) */
		if (ioctl(fd, EVIOCGID, &id) == 0 && id.bustype == BUS_BLUETOOTH &&
		    ioctl(fd, EVIOCGUNIQ(sizeof(uniq) - 1), uniq) >= 0 && strlen(uniq) == 17) {
			for (i = 0; i < 17; i++) {
				addr[i] = (char)toupper((unsigned char)uniq[i]);
			}
		}
		pthread_mutex_lock(&s_kbd_mx);
		memcpy(d->addr, addr, sizeof(d->addr));
		d->kbd = 1;
		s_kbds++;
		pthread_mutex_unlock(&s_kbd_mx);
	}
	ioctl(fd, EVIOCGRAB, 1);		/* the keys are the machine's alone (not the Linux console's) */
}

static void scan(void)
{
	DIR *dir = opendir("/dev/input");
	struct dirent *e;

	if (dir == NULL) {
		return;
	}
	while ((e = readdir(dir)) != NULL) {
		dev_open(e->d_name);
	}
	closedir(dir);
}

static void on_key(Dev *d, UINT code, int value)
{
	UINT8 n;

	if (s_keylog && code < BTN_MISC) {
		fprintf(stderr, "key %llu %s code %u value %d\n", (unsigned long long)(pal_now_us() / 1000), d->name, code, value);
	}

	if (code == BTN_LEFT || code == BTN_RIGHT) {
		const UINT8 bit = (code == BTN_LEFT) ? 0x80 : 0x20;

		s_mouse_btn = value ? (UINT8)(s_mouse_btn & ~bit) : (UINT8)(s_mouse_btn | bit);
		if (value == 1 && code == BTN_LEFT) {
			__atomic_add_fetch(&s_presses, 1, __ATOMIC_ACQ_REL);
		}
		return;
	}
	if (code == BTN_MIDDLE) {		/* the mouse's middle button: the menu, as F12 */
		if (value == 1) {
			s_menu_req = 1;
		}
		return;
	}
	if (d->pad && code >= BTN_MISC) {
		UINT8 bit = 0;

		switch (code) {
		case BTN_SOUTH: case BTN_NORTH: case BTN_TRIGGER: case BTN_TOP: case BTN_TL:
			bit = 1;
			break;
		case BTN_EAST: case BTN_WEST: case BTN_THUMB: case BTN_THUMB2: case BTN_TR:
			bit = 2;
			break;
		case BTN_DPAD_UP: d->hat = value ? (d->hat | 1) : (d->hat & ~1); break;
		case BTN_DPAD_DOWN: d->hat = value ? (d->hat | 2) : (d->hat & ~2); break;
		case BTN_DPAD_LEFT: d->hat = value ? (d->hat | 4) : (d->hat & ~4); break;
		case BTN_DPAD_RIGHT: d->hat = value ? (d->hat | 8) : (d->hat & ~8); break;
		case BTN_START: case BTN_MODE:
			if (value == 1) {
				s_menu_req = 1;
			}
			break;
		default:
			break;
		}
		d->btns = value ? (d->btns | bit) : (UINT8)(d->btns & ~bit);
		pad_update();
		return;
	}
	if (value == 2 || code > KEY_MAX) {	/* the host's own repeat: the machine's keyboard repeats by itself */
		return;
	}
	if (code == KEY_PAUSE || code == KEY_F11 || code == KEY_F12) {
		if (value == 1) {
			s_menu_req = 1;
		}
		return;
	}
	n = s_map[code];
	if (n == NOKEY) {
		return;
	}
	if (value) {
		if (s_held[n]++ == 0) {
			kq_push(n, 1);
		}
	}
	else if (s_held[n] && --s_held[n] == 0) {
		kq_push(n, 0);
	}
	if (s_keylog) {
		fprintf(stderr, "  -> %02x held %u\n", n, s_held[n]);
	}
}

static void on_abs(Dev *d, UINT code, int value)
{
	if (!d->pad) {
		return;
	}
	if (code == ABS_X || code == ABS_Y) {
		const int i = (int)(code - ABS_X);
		const SINT64 span = (SINT64)d->amax[i] - d->amin[i];
		const int v = (int)(((SINT64)value - d->amin[i]) * 65535 / span) - 32768;
		const UINT8 lo = (i == 0) ? 4 : 1, hi = (i == 0) ? 8 : 2;

		d->dirs = (UINT8)(d->dirs & ~(lo | hi));
		if (v < -AXIS_DEAD) {
			d->dirs |= lo;
		}
		else if (v > AXIS_DEAD) {
			d->dirs |= hi;
		}
	}
	else if (code == ABS_HAT0X) {
		d->hat = (UINT8)((d->hat & ~0x0c) | ((value < 0) ? 4 : (value > 0) ? 8 : 0));
	}
	else if (code == ABS_HAT0Y) {
		d->hat = (UINT8)((d->hat & ~0x03) | ((value < 0) ? 1 : (value > 0) ? 2 : 0));
	}
	else {
		return;
	}
	pad_update();
}

static void *input_thread(void *arg)
{
	struct pollfd pfd[MAX_DEV + 1];
	Dev *who[MAX_DEV + 1];
	int i, n;

	(void)arg;
	while (!s_quit) {
		n = 0;
		pfd[n].fd = s_inotify;
		pfd[n].events = POLLIN;
		who[n++] = NULL;
		for (i = 0; i < MAX_DEV; i++) {
			if (s_dev[i].fd >= 0) {
				pfd[n].fd = s_dev[i].fd;
				pfd[n].events = POLLIN;
				who[n++] = &s_dev[i];
			}
		}
		if (poll(pfd, (nfds_t)n, 500) <= 0) {
			continue;
		}
		for (i = 0; i < n; i++) {
			if (!pfd[i].revents) {
				continue;
			}
			if (who[i] == NULL) {		/* a device appeared (or its node changed) */
				char buf[1024];

				while (read(s_inotify, buf, sizeof(buf)) > 0) {
				}
				usleep(50000);		/* udev sets the node's mode after creating it */
				scan();
				continue;
			}
			if (pfd[i].revents & (POLLERR | POLLHUP)) {
				dev_close(who[i]);
				continue;
			}
			for (;;) {
				struct input_event ev[32];
				const ssize_t got = read(who[i]->fd, ev, sizeof(ev));
				int k;

				if (got < (ssize_t)sizeof(ev[0])) {
					if (got < 0 && errno != EAGAIN && errno != EINTR) {
						dev_close(who[i]);
					}
					break;
				}
				for (k = 0; k < (int)(got / (ssize_t)sizeof(ev[0])); k++) {
					if (ev[k].type == EV_KEY) {
						on_key(who[i], ev[k].code, ev[k].value);
					}
					else if (ev[k].type == EV_REL) {
						if (ev[k].code == REL_X) {
							__atomic_add_fetch(&s_mouse_dx, ev[k].value, __ATOMIC_ACQ_REL);
						}
						else if (ev[k].code == REL_Y) {
							__atomic_add_fetch(&s_mouse_dy, ev[k].value, __ATOMIC_ACQ_REL);
						}
						else if (ev[k].code == REL_WHEEL) {
							__atomic_add_fetch(&s_wheel, ev[k].value, __ATOMIC_ACQ_REL);
						}
					}
					else if (ev[k].type == EV_ABS) {
						on_abs(who[i], ev[k].code, ev[k].value);
					}
				}
			}
		}
	}
	return NULL;
}

void pal_input_open(int cpu)
{
	int i;

	map_init();
	s_keylog = getenv("PC98_KEYLOG") != NULL;
	for (i = 0; i < MAX_DEV; i++) {
		s_dev[i].fd = -1;
	}
	s_inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (s_inotify >= 0) {
		inotify_add_watch(s_inotify, "/dev/input", IN_CREATE | IN_ATTRIB);
	}
	scan();
	pthread_create(&s_thread, NULL, input_thread, NULL);
	pal_thread_setup(s_thread, cpu, 0);
}

void pal_input_close(void)
{
	int i;

	s_quit = 1;
	pthread_join(s_thread, NULL);
	for (i = 0; i < MAX_DEV; i++) {
		dev_close(&s_dev[i]);
	}
	if (s_inotify >= 0) {
		close(s_inotify);
	}
}
