/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * attmon.c - development: prints every ATT notification and indication the Bluetooth adapter receives, with the
 * attribute handle and the time in ms, from the kernel's HCI monitor channel (what btmon reads). Shows what a
 * keyboard sends on each of its characteristics, whether or not bluetoothd passes it on.
 *   attmon [seconds]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/socket.h>
#include <poll.h>

#define AF_BT		31
#define BTPROTO_HCI	1
#define HCI_CHANNEL_MONITOR 2
#define HCI_DEV_NONE	0xffff
#define MON_ACL_RX	5

struct sockaddr_hci {
	unsigned short family;
	unsigned short dev;
	unsigned short channel;
};

static unsigned long long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (unsigned long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int main(int argc, char **argv)
{
	struct sockaddr_hci a;
	unsigned char b[4096];
	const unsigned long long end = now_ms() + (unsigned long long)(argc > 1 ? atoi(argv[1]) : 60) * 1000;
	int s = socket(AF_BT, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);

	if (s < 0) {
		perror("socket");
		return 1;
	}
	memset(&a, 0, sizeof(a));
	a.family = AF_BT;
	a.dev = HCI_DEV_NONE;
	a.channel = HCI_CHANNEL_MONITOR;
	if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0) {
		perror("bind");
		return 1;
	}
	while (now_ms() < end) {
		struct pollfd p = { s, POLLIN, 0 };
		int n, i;

		if (poll(&p, 1, 200) <= 0) {
			continue;
		}
		n = (int)read(s, b, sizeof(b));
		/* monitor header: opcode(2) index(2) len(2); ACL: handle(2) len(2); L2CAP: len(2) cid(2); ATT: op(1) handle(2) value */
		if (n < 6 + 4 + 4 + 3 || (b[0] | b[1] << 8) != MON_ACL_RX) {
			continue;
		}
		if ((b[12] | b[13] << 8) != 4) {			/* the ATT channel */
			continue;
		}
		if (b[14] != 0x1b && b[14] != 0x1d) {			/* notification, indication */
			continue;
		}
		printf("%llu h%04x", now_ms() % 100000000ull, b[15] | b[16] << 8);
		for (i = 17; i < n; i++) {
			printf(" %02x", b[i]);
		}
		printf("\n");
		fflush(stdout);
	}
	return 0;
}
