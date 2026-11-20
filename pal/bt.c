/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * bt.c - Bluetooth for the settings window, through BlueZ's own bluetoothctl (a separate program: nothing of BlueZ
 * is linked in). Listing, pairing and removing only; a paired device then arrives as an ordinary input device
 * (input_evdev.c). The pairings are kept on the card by /usr/sbin/bt-save, since the root file system is in RAM. */
#include <compiler.h>
#include <ctype.h>
#include <stdio.h>
#include "pal.h"
#include "../app/ui/menu.h"

static int s_scanning;

/* "Device AA:BB:CC:DD:EE:FF Name ..." lines of a bluetoothctl command into out; returns how many were added */
static int read_devices(const char *cmd, BtDevice *out, int max, int n)
{
	FILE *f = popen(cmd, "r");
	char line[256];

	if (f == NULL) {
		return n;
	}
	while (fgets(line, sizeof(line), f) && n < max) {
		char *p = strstr(line, "Device "), *name;
		size_t len;
		int i, dup = 0;

		if (p == NULL || strlen(p) < 7 + 17) {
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
	const int np = read_devices("bluetoothctl devices Paired 2>/dev/null", paired, 16, 0);
	int i, n = 0;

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

	if (!addr_ok(addr)) {
		return;
	}
	snprintf(cmd, sizeof(cmd), "bluetoothctl remove %s >/dev/null 2>&1; /usr/sbin/bt-save", addr);
	if (system(cmd)) {
	}
}
