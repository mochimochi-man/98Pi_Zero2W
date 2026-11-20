/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * inject.c - development: a keyboard and a mouse that are not there. Creates one of each through uinput and
 * plays the steps given on the command line into them, so the program can be worked from a shell on the board
 * the way a person at it would (the events arrive through /dev/input like any other device's).
 *
 *   inject step...
 *     k:NAME    press and release a key: a Linux key number, or one of esc enter tab up down left right f12 space bs
 *     t:TEXT    type letters and digits
 *     m:DX,DY   move the mouse      c  click the left button      d / u  button down / up
 *     w:N       wheel               s:MS  wait
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/uinput.h>

static void emit(int fd, int type, int code, int value)
{
	struct input_event ev;

	memset(&ev, 0, sizeof(ev));
	ev.type = (unsigned short)type;
	ev.code = (unsigned short)code;
	ev.value = value;
	if (write(fd, &ev, sizeof(ev)) != sizeof(ev)) {
	}
}

static void syn(int fd)
{
	emit(fd, EV_SYN, SYN_REPORT, 0);
	usleep(30000);
}

static int make(const char *name, int mouse)
{
	struct uinput_setup us;
	int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK), i;

	if (fd < 0) {
		perror("/dev/uinput");
		exit(1);
	}
	ioctl(fd, UI_SET_EVBIT, EV_KEY);
	if (mouse) {
		ioctl(fd, UI_SET_KEYBIT, BTN_LEFT);
		ioctl(fd, UI_SET_KEYBIT, BTN_RIGHT);
		ioctl(fd, UI_SET_EVBIT, EV_REL);
		ioctl(fd, UI_SET_RELBIT, REL_X);
		ioctl(fd, UI_SET_RELBIT, REL_Y);
		ioctl(fd, UI_SET_RELBIT, REL_WHEEL);
	}
	else {
		for (i = 1; i < 128; i++) {
			ioctl(fd, UI_SET_KEYBIT, i);
		}
	}
	memset(&us, 0, sizeof(us));
	us.id.bustype = BUS_VIRTUAL;
	us.id.vendor = 0x98;
	us.id.product = mouse ? 2 : 1;
	snprintf(us.name, sizeof(us.name), "%s", name);
	ioctl(fd, UI_DEV_SETUP, &us);
	ioctl(fd, UI_DEV_CREATE);
	return fd;
}

static int key_of(const char *n)
{
	static const struct { const char *name; int key; } t[] = {
		{ "esc", KEY_ESC }, { "enter", KEY_ENTER }, { "tab", KEY_TAB }, { "up", KEY_UP }, { "down", KEY_DOWN },
		{ "left", KEY_LEFT }, { "right", KEY_RIGHT }, { "f12", KEY_F12 }, { "space", KEY_SPACE }, { "bs", KEY_BACKSPACE },
	};
	unsigned i;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		if (!strcmp(n, t[i].name)) {
			return t[i].key;
		}
	}
	return atoi(n);
}

static int key_of_char(char c)
{
	static const char *const rows[4] = { "1234567890", "qwertyuiop", "asdfghjkl", "zxcvbnm" };
	static const int first[4] = { KEY_1, KEY_Q, KEY_A, KEY_Z };
	int r;

	if (c >= 'A' && c <= 'Z') {
		c = (char)(c - 'A' + 'a');
	}
	for (r = 0; r < 4; r++) {
		const char *p = strchr(rows[r], c);

		if (p && c) {
			return first[r] + (int)(p - rows[r]);
		}
	}
	return (c == '-') ? KEY_MINUS : (c == ' ') ? KEY_SPACE : (c == '.') ? KEY_DOT : 0;
}

static void tap(int fd, int key)
{
	if (key) {
		emit(fd, EV_KEY, key, 1);
		syn(fd);
		emit(fd, EV_KEY, key, 0);
		syn(fd);
	}
}

int main(int argc, char **argv)
{
	const int kb = make("98Pi Zero2W test keyboard", 0), ms = make("98Pi Zero2W test mouse", 1);
	int i;

	sleep(1);					/* the program opens the new devices */
	for (i = 1; i < argc; i++) {
		const char *a = argv[i];

		if (a[0] == 'k') {
			tap(kb, key_of(a + 2));
		}
		else if (a[0] == 't') {
			const char *p;

			for (p = a + 2; *p; p++) {
				tap(kb, key_of_char(*p));
			}
		}
		else if (a[0] == 'm') {
			int dx = 0, dy = 0, n;

			sscanf(a + 2, "%d,%d", &dx, &dy);
			for (n = 0; n < 8; n++) {		/* in steps, as a hand moves it */
				emit(ms, EV_REL, REL_X, dx / 8 + (n == 7 ? dx % 8 : 0));
				emit(ms, EV_REL, REL_Y, dy / 8 + (n == 7 ? dy % 8 : 0));
				syn(ms);
			}
		}
		else if (a[0] == 'c' || a[0] == 'd' || a[0] == 'u') {
			if (a[0] != 'u') {
				emit(ms, EV_KEY, BTN_LEFT, 1);
				syn(ms);
			}
			if (a[0] != 'd') {
				emit(ms, EV_KEY, BTN_LEFT, 0);
				syn(ms);
			}
		}
		else if (a[0] == 'w') {
			emit(ms, EV_REL, REL_WHEEL, atoi(a + 2));
			syn(ms);
		}
		else if (a[0] == 's') {
			usleep((useconds_t)atoi(a + 2) * 1000);
		}
		usleep(120000);
	}
	sleep(1);
	return 0;
}
