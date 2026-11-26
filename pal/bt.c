/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * bt.c - Bluetooth for the settings window, through BlueZ's own bluetoothctl (a separate program: nothing of BlueZ
 * is linked in). Listing, pairing and removing only; a paired device then arrives as an ordinary input device
 * (input_evdev.c). The pairings are kept on the card by /usr/sbin/bt-save, since the root file system is in RAM.
 * Also the pairing without the settings window in the first minute after start (pal_bt_auto_start). */
#include <compiler.h>
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include "pal.h"
#include "../app/ui/menu.h"

static int s_scanning;
static void auto_cancel(void);

/* "Device AA:BB:CC:DD:EE:FF Name ..." lines of a bluetoothctl command into out; returns how many were added */
static int read_devices(const char *cmd, BtDevice *out, int max, int n)
{
	FILE *f = popen(cmd, "r");
	char line[256];

	if (f == NULL) {
		return n;
	}
	while (fgets(line, sizeof(line), f) && n < max) {
		char *p = line, *name;
		size_t len;
		int i, dup = 0;

		/* only the list's own lines: while a search runs, bluetoothctl also prints what changes
		 * ("[CHG] Device AA:.. RSSI: ..."), and those are not devices to list */
		if (strncmp(p, "Device ", 7) || strlen(p) < 7 + 17) {
			continue;
		}
		p += 7;
		name = p + 17;
		while (*name == ' ') {
			name++;
		}
		len = strlen(name);
		while (len && (name[len - 1] == '\n' || name[len - 1] == '\r' || name[len - 1] == ' ')) {
			name[--len] = '\0';
		}
		p[17] = '\0';
		for (i = 0; i < n; i++) {
			if (!strcmp(out[i].addr, p)) {
				dup = 1;
			}
		}
		if (dup) {
			continue;
		}
		memset(&out[n], 0, sizeof(out[n]));
		snprintf(out[n].addr, sizeof(out[n].addr), "%s", p);
		/* a device that has not told its name is listed under its address with dashes: no name then */
		if (!(len == 17 && name[2] == '-' && name[5] == '-')) {
			snprintf(out[n].name, sizeof(out[n].name), "%s", name);
		}
		n++;
	}
	pclose(f);
	return n;
}

static int in_list(const BtDevice *list, int n, const char *addr)
{
	int i;

	for (i = 0; i < n; i++) {
		if (!strcmp(list[i].addr, addr)) {
			return 1;
		}
	}
	return 0;
}

/* scan 0: the paired devices. scan 1: the devices in range that are not paired and have a name (a search is
 * started and kept running until a call with scan 0). Returns how many. */
int pal_bt_list(void *vout, int max, int scan)
{
	BtDevice *out = (BtDevice *)vout, paired[16], conn[16];
	int np, i, n = 0;

	auto_cancel();				/* the settings window has Bluetooth now */
	np = read_devices("bluetoothctl devices Paired 2>/dev/null", paired, 16, 0);
	if (!scan) {
		const int nc = read_devices("bluetoothctl devices Connected 2>/dev/null", conn, 16, 0);

		if (s_scanning) {
			if (system("killall -q bluetoothctl 2>/dev/null")) {
			}
			s_scanning = 0;
		}
		for (i = 0; i < np && n < max; i++) {
			out[n] = paired[i];
			out[n].paired = 1;
			out[n].connected = (UINT8)in_list(conn, nc, paired[i].addr);
			n++;
		}
		return n;
	}
	if (!s_scanning) {
		if (system("bluetoothctl --timeout 120 scan on >/dev/null 2>&1 &")) {
		}
		s_scanning = 1;
	}
	{
		BtDevice all[32];
		const int na = read_devices("bluetoothctl devices 2>/dev/null", all, 32, 0);

		for (i = 0; i < na && n < max; i++) {
			if (all[i].name[0] && !in_list(paired, np, all[i].addr)) {
				out[n++] = all[i];
			}
		}
	}
	return n;
}

static int addr_ok(const char *a)
{
	int i;

	if (strlen(a) != 17) {
		return 0;
	}
	for (i = 0; i < 17; i++) {
		if ((i % 3 == 2) ? (a[i] != ':') : !isxdigit((unsigned char)a[i])) {
			return 0;
		}
	}
	return 1;
}

/* pair, trust (so that it may connect by itself from now on) and connect. 0 = paired. Takes some seconds. */
int pal_bt_pair(const char *addr)
{
	char cmd[512];
	FILE *f;
	int ok = 0;

	auto_cancel();
	if (!addr_ok(addr)) {
		return -1;
	}
	if (s_scanning) {
		if (system("killall -q bluetoothctl 2>/dev/null")) {
		}
		s_scanning = 0;
	}
	snprintf(cmd, sizeof(cmd),
		 "(echo 'agent NoInputNoOutput'; sleep 1; echo default-agent; sleep 1; echo 'scan on'; sleep 3; echo 'pair %s'; sleep 10; "
		 "echo 'trust %s'; sleep 1; echo 'connect %s'; sleep 6; echo quit) | bluetoothctl >/dev/null 2>&1", addr, addr, addr);
	if (system(cmd)) {
	}
	snprintf(cmd, sizeof(cmd), "bluetoothctl info %s 2>/dev/null", addr);
	f = popen(cmd, "r");
	if (f) {
		char line[128];

		while (fgets(line, sizeof(line), f)) {
			if (strstr(line, "Paired: yes")) {
				ok = 1;
			}
		}
		pclose(f);
	}
	if (ok && system("/usr/sbin/bt-save")) {
	}
	return ok ? 0 : -1;
}

void pal_bt_remove(const char *addr)
{
	char cmd[128];

	auto_cancel();
	if (!addr_ok(addr)) {
		return;
	}
	snprintf(cmd, sizeof(cmd), "bluetoothctl remove %s >/dev/null 2>&1; /usr/sbin/bt-save", addr);
	if (system(cmd)) {
	}
}

/* ---- pairing without the settings window ----
 * Without a keyboard nothing opens the settings window, so a keyboard that is not paired (the first time, after it
 * was paired with something else, after it was made to forget, or after it took a new address, as some do each time
 * they are put into pairing) would leave no way in. For the first AUTO_S seconds after start, a keyboard or mouse that
 * is waiting to be paired (Bluetooth LE, advertising as discoverable, a HID device; paired with no number typed) is
 * paired, trusted, connected, the older pairings of the same name that are not connected are removed, and it is kept on
 * the card. The search ends for good when a keyboard is there (USB or Bluetooth; not the keyboard input some
 * Bluetooth mice bring), after AUTO_S seconds (a pairing
 * under way is finished), or when the settings window turns to Bluetooth. Paired devices coming back need none of
 * this: bluetoothd lets them in at any time. */
#define AUTO_S		60
#define AUTO_POLL_US	1000000		/* a look at what the search found, this often */
#define AUTO_LOOKS	3		/* a device seen this often and never as a HID device is not looked at again */
#define AUTO_SEEN	48

extern char **environ;

static pthread_t s_auto;
static int s_auto_on;
static pthread_mutex_t s_auto_mx = PTHREAD_MUTEX_INITIALIZER;
static volatile int s_auto_cancel;
static pid_t s_auto_pid[2];		/* the search, the pairing: each a process group of its own (0 none) */

/* a shell command as a process group of its own, so that all of it can be stopped. posix_spawn and not fork: the
 * program's memory is locked and large, and a fork would mark it all copy-on-write under the running machine.
 * 0 = not started (cancelled, or it could not be) */
static pid_t auto_spawn(int slot, const char *cmd)
{
	char *argv[] = { "sh", "-c", (char *)cmd, NULL };
	posix_spawnattr_t at;
	pid_t pid = 0;

	posix_spawnattr_init(&at);
	posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
	posix_spawnattr_setpgroup(&at, 0);
	pthread_mutex_lock(&s_auto_mx);
	if (s_auto_cancel || posix_spawn(&pid, "/bin/sh", NULL, &at, argv, environ) != 0) {
		pid = 0;
	}
	s_auto_pid[slot] = pid;
	pthread_mutex_unlock(&s_auto_mx);
	posix_spawnattr_destroy(&at);
	return pid;
}

static void auto_wait(int slot, pid_t pid)
{
	int st;

	if (pid > 0) {
		while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
		}
	}
	pthread_mutex_lock(&s_auto_mx);
	s_auto_pid[slot] = 0;
	pthread_mutex_unlock(&s_auto_mx);
}

static void auto_cancel(void)
{
	int i;

	pthread_mutex_lock(&s_auto_mx);
	s_auto_cancel = 1;
	for (i = 0; i < 2; i++) {
		if (s_auto_pid[i] > 0) {
			kill(-s_auto_pid[i], SIGTERM);
		}
	}
	pthread_mutex_unlock(&s_auto_mx);
}

/* 1: a HID device waiting to be paired; 0: not now; -1: not a HID device (as far as it has told) */
static int auto_check(const char *addr)
{
	char cmd[64], line[256];
	int hid = 0, flags = -1, next_flags = 0;
	FILE *f;

	snprintf(cmd, sizeof(cmd), "bluetoothctl info %s 2>/dev/null", addr);
	f = popen(cmd, "r");
	if (f == NULL) {
		return 0;
	}
	while (fgets(line, sizeof(line), f)) {
		if (strstr(line, "Device ")) {		/* the heading, or what changes on some device ("[CHG] Device ..") */
			continue;
		}
		if (next_flags) {			/* the flags' byte, on the line after their name */
			unsigned v;

			next_flags = 0;
			if (sscanf(line, " %2x", &v) == 1) {
				flags = (int)v;
			}
		}
		if (strstr(line, "Paired: yes")) {
			hid = -2;
		}
		else if (hid >= 0 && (strstr(line, "Icon: input-keyboard") || strstr(line, "Icon: input-mouse") ||
				      strstr(line, "Human Interface Device"))) {
			hid = 1;
		}
		else if (strstr(line, "AdvertisingFlags:")) {
			next_flags = 1;
		}
	}
	pclose(f);
	if (hid < 0) {
		return 0;
	}
	if (!hid) {
		return -1;
	}
	return (flags >= 0 && (flags & 3)) ? 1 : 0;	/* LE limited or general discoverable: in pairing */
}

static int auto_paired(const char *addr)
{
	char cmd[64], line[128];
	int ok = 0;
	FILE *f;

	snprintf(cmd, sizeof(cmd), "bluetoothctl info %s 2>/dev/null", addr);
	f = popen(cmd, "r");
	if (f) {
		while (fgets(line, sizeof(line), f)) {
			if (!strstr(line, "Device ") && strstr(line, "Paired: yes")) {	/* not another device's change */
				ok = 1;
			}
		}
		pclose(f);
	}
	return ok;
}

/* the keyboards there now (USB or Bluetooth). A Bluetooth device's keyboard input counts unless the device is a
 * mouse: some mice bring a keyboard input of their own, and they are no way to work the machine */
static int auto_keyboards(void)
{
	static struct {
		char	addr[18];
		UINT8	mouse;
	} known[8];				/* what each Bluetooth device was found to be, asked once */
	static int nknown;
	char addr[16][18];
	int n = pal_input_keyboards(addr, 16), i, k, count = 0;

	for (i = 0; i < n; i++) {
		int mouse = 0;

		if (i >= 16 || addr[i][0] == '\0') {
			count++;
			continue;
		}
		for (k = 0; k < nknown && strcmp(known[k].addr, addr[i]); k++) {
		}
		if (k < nknown) {
			mouse = known[k].mouse;
		}
		else {
			char cmd[64], line[256];
			int told = 0;
			FILE *f;

			snprintf(cmd, sizeof(cmd), "bluetoothctl info %s 2>/dev/null", addr[i]);
			f = popen(cmd, "r");
			if (f) {
				while (fgets(line, sizeof(line), f)) {
					if (strstr(line, "Device ")) {	/* the heading, or another device's change */
						continue;
					}
					if (strstr(line, "Icon:")) {
						told = 1;
						mouse = strstr(line, "input-mouse") != NULL;
					}
				}
				pclose(f);
			}
			if (told && nknown < 8) {
				snprintf(known[nknown].addr, sizeof(known[nknown].addr), "%s", addr[i]);
				known[nknown].mouse = (UINT8)mouse;
				nknown++;
			}
		}
		if (!mouse) {
			count++;
		}
	}
	return count;
}

static void auto_pair(const char *addr, const char *name)
{
	char cmd[512];
	pid_t pid;

	pal_log("bt auto: pairing %s [%s]\n", addr, name);
	snprintf(cmd, sizeof(cmd),
		 "(echo 'agent NoInputNoOutput'; sleep 1; echo default-agent; sleep 1; echo 'pair %s'; sleep 10; "
		 "echo 'trust %s'; sleep 1; echo 'connect %s'; sleep 6; echo quit) | bluetoothctl >/dev/null 2>&1", addr, addr, addr);
	pid = auto_spawn(1, cmd);
	if (pid <= 0) {
		return;
	}
	auto_wait(1, pid);
	if (!auto_paired(addr)) {
		pal_log("bt auto: %s not paired\n", addr);
		return;
	}
	if (name[0]) {				/* the same device under its older addresses: they never answer again */
		BtDevice paired[16], conn[16];
		const int np = read_devices("bluetoothctl devices Paired 2>/dev/null", paired, 16, 0);
		const int nc = read_devices("bluetoothctl devices Connected 2>/dev/null", conn, 16, 0);
		int i;

		for (i = 0; i < np; i++) {
			if (strcmp(paired[i].addr, addr) && !strcmp(paired[i].name, name) && !in_list(conn, nc, paired[i].addr) &&
			    addr_ok(paired[i].addr)) {
				snprintf(cmd, sizeof(cmd), "bluetoothctl remove %s >/dev/null 2>&1", paired[i].addr);
				if (system(cmd)) {
				}
				pal_log("bt auto: removed %s\n", paired[i].addr);
			}
		}
	}
	if (system("/usr/sbin/bt-save")) {
	}
	pal_log("bt auto: %s paired and kept\n", addr);
}

static void *auto_thread(void *arg)
{
	const UINT64 t0 = pal_now_us();
	struct {
		char	addr[18];
		int	looks;
	} seen[AUTO_SEEN];
	int nseen = 0;
	pid_t search;

	(void)arg;
	/* on the core Linux and the input have (the others are the machine's, the picture's and the sound's);
	 * the commands started from here stay on it too */
	pal_thread_setup(pthread_self(), 0, 0);
	if (auto_keyboards() > 0) {
		pal_log("bt auto: a keyboard is there, no search\n");
		return NULL;
	}
	/* ends by itself a little after AUTO_S, should this thread be gone by then. Right after the board starts the
	 * controller is not up yet, and a search started then finds nothing: wait for it first */
	search = auto_spawn(0, "n=0; until bluetoothctl --timeout 2 show 2>/dev/null | grep -q 'Powered: yes'; do "
			       "n=$((n + 1)); [ $n -ge 60 ] && exit 0; sleep 1; done; "
			       "exec bluetoothctl --timeout 75 scan le >/dev/null 2>&1");
	pal_log("bt auto: search %s\n", search > 0 ? "on" : "not started");
	while (search > 0 && !s_auto_cancel && auto_keyboards() == 0 && pal_now_us() - t0 < (UINT64)AUTO_S * 1000000) {
		BtDevice all[32], paired[16];
		int na, np, i, k;

		pal_sleep_us(AUTO_POLL_US);
		na = read_devices("bluetoothctl devices 2>/dev/null", all, 32, 0);
		np = read_devices("bluetoothctl devices Paired 2>/dev/null", paired, 16, 0);
		for (i = 0; i < na && !s_auto_cancel && auto_keyboards() == 0; i++) {
			int r;

			if (in_list(paired, np, all[i].addr) || !addr_ok(all[i].addr)) {
				continue;
			}
			for (k = 0; k < nseen && strcmp(seen[k].addr, all[i].addr); k++) {
			}
			if (k < nseen && seen[k].looks >= AUTO_LOOKS) {
				continue;
			}
			if (k == nseen) {
				if (nseen == AUTO_SEEN) {
					continue;
				}
				snprintf(seen[k].addr, sizeof(seen[k].addr), "%s", all[i].addr);
				seen[k].looks = 0;
				nseen++;
			}
			r = auto_check(all[i].addr);
			if (r < 0) {
				seen[k].looks++;
			}
			else if (r > 0) {
				seen[k].looks = AUTO_LOOKS;	/* once, whatever comes of it */
				auto_pair(all[i].addr, all[i].name);
				break;			/* the list again: a keyboard may be there now */
			}
		}
	}
	pal_log("bt auto: search off (%s, %u s)\n", s_auto_cancel ? "cancelled" : auto_keyboards() ? "keyboard" : "time",
		(unsigned)((pal_now_us() - t0) / 1000000));
	if (search > 0) {
		pthread_mutex_lock(&s_auto_mx);
		kill(-search, SIGTERM);
		pthread_mutex_unlock(&s_auto_mx);
		auto_wait(0, search);
	}
	return NULL;
}

void pal_bt_auto_start(void)
{
	if (s_auto_on) {
		return;
	}
	s_auto_cancel = 0;
	if (pthread_create(&s_auto, NULL, auto_thread, NULL) == 0) {
		s_auto_on = 1;
	}
}

void pal_bt_auto_stop(void)
{
	auto_cancel();
	if (s_auto_on) {
		struct timespec until;

		/* a few seconds at most: with bluetoothd gone a bluetoothctl it reads from never ends, and the thread
		 * with it; left so, it goes with the program (which ends or runs again) */
		clock_gettime(CLOCK_REALTIME, &until);
		until.tv_sec += 3;
		if (pthread_timedjoin_np(s_auto, NULL, &until)) {
			pal_log("bt auto: the search did not end\n");
		}
		s_auto_on = 0;
	}
}
