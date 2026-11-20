/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * tryboot.c - development: restart the board once with tryboot.txt instead of config.txt (the Raspberry Pi
 * firmware's one-shot boot). If what tryboot.txt names does not come up, turning the power off and on boots
 * config.txt as before. Busybox's reboot cannot pass the "tryboot" argument, so this asks the kernel directly.
 *   tryboot          (after sync; the card's files must be in place) */
#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/reboot.h>

int main(void)
{
	sync();
	if (syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_RESTART2, "0 tryboot") != 0) {
		perror("reboot");
		return 1;
	}
	return 0;
}
