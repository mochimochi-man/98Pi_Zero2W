/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * fdd_hw_pi.c - the 98FDD pHAT on the Pi's 40-pin header (fdd_hw.h).
 *
 * The lines are driven through /dev/gpiomem (BCM2837 registers): an output is made active by driving its GPIO low;
 * "inactive" is the GPIO high, and when the program lets go of the board every line goes back to an input (the board's
 * 10k pull-ups keep them inactive). Inputs come through 74LVC14 inverters: high at the GPIO = active on the cable.
 *
 * RDATA (GPIO9) and WDATA (GPIO10) are SPI0 MISO and MOSI. SPI0 is not on at boot: when the board is found, the
 * program loads spidev with a buffer that holds a whole revolution and applies the firmware's spi0-0cs overlay through
 * configfs (pins 9/10/11 only; GPIO7/8 are not touched). Nothing on the boot partition is changed. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <linux/spi/spidev.h>
#include "fdd_hw.h"
#include "pal.h"

#define SPI_HZ		8000000u
#define SPI_BUFSIZ	(1024 * 1024)
#define SPI_DEV		"/dev/spidev0.0"
#define OVL_DIR		"/sys/kernel/config/device-tree/overlays/98pi-fdd"
#define OVL_FILE	"/sd/overlays/spi0-0cs.dtbo"

/* GPIO numbers */
enum {
	G_DENS = 4, G_SPA = 17, G_SPB = 18, G_DS0 = 22, G_DS1 = 23, G_DS2 = 24, G_MOTOR = 25, G_DIR = 5, G_STEP = 6,
	G_WGATE = 12, G_SIDE = 16, G_INDEX = 27, G_TRK00 = 13, G_WPT = 19, G_READY = 26
};
static const int s_outputs[] = { G_DENS, G_DS0, G_DS1, G_DS2, G_MOTOR, G_DIR, G_STEP, G_WGATE, G_SIDE };
static const int s_inputs[] = { G_INDEX, G_TRK00, G_WPT, G_READY };
static const int s_sel_gpio[HW_SEL_COUNT] = { G_DS0, G_DS1, G_DS2 };

/* BCM2837 GPIO registers (32-bit words) */
#define GPFSEL(n)	((n) / 10)
#define GPSET0		(0x1c / 4)
#define GPCLR0		(0x28 / 4)
#define GPLEV0		(0x34 / 4)
#define GPPUD		(0x94 / 4)
#define GPPUDCLK0	(0x98 / 4)

static volatile uint32_t *s_gpio;
static int s_spi = -1;
static uint8_t *s_ones;				/* what MOSI sends while reading: WDATA stays inactive */
static uint32_t s_spi_max;			/* the most one SPI message may carry */

static void gpio_mode(int g, int mode)		/* 0 input, 1 output */
{
	uint32_t v = s_gpio[GPFSEL(g)];

	v &= ~(7u << ((g % 10) * 3));
	v |= (uint32_t)mode << ((g % 10) * 3);
	s_gpio[GPFSEL(g)] = v;
}

static void gpio_high(int g) { s_gpio[GPSET0] = 1u << g; }
static void gpio_low(int g) { s_gpio[GPCLR0] = 1u << g; }
static int gpio_in(int g) { return (s_gpio[GPLEV0] >> g) & 1; }

static void gpio_pull(uint32_t mask, int pud)	/* 0 off, 1 down, 2 up */
{
	s_gpio[GPPUD] = (uint32_t)pud;
	usleep(10);
	s_gpio[GPPUDCLK0] = mask;
	usleep(10);
	s_gpio[GPPUD] = 0;
	s_gpio[GPPUDCLK0] = 0;
}

static uint64_t hw_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void hw_sleep(uint32_t us)
{
	struct timespec ts;

	ts.tv_sec = us / 1000000u;
	ts.tv_nsec = (long)(us % 1000000u) * 1000;
	while (nanosleep(&ts, &ts) && errno == EINTR) {
	}
}

static void spin_until(uint64_t t)
{
	while (hw_now() < t) {
	}
}

/* the inverters' outputs read low with pull-ups on: something drives them, the board is there */
static int board_present(void)
{
	uint32_t mask = 0;
	size_t i;
	int low = 0;

	for (i = 0; i < sizeof(s_inputs) / sizeof(s_inputs[0]); i++) {
		gpio_mode(s_inputs[i], 0);
		mask |= 1u << s_inputs[i];
	}
	gpio_pull(mask, 2);
	usleep(1000);
	for (i = 0; i < sizeof(s_inputs) / sizeof(s_inputs[0]); i++) {
		low += !gpio_in(s_inputs[i]);
	}
	gpio_pull(mask, 1);			/* back to the pull-down these pins have from reset */
	return low >= 3;
}

static int write_file(const char *path, const void *data, size_t len)
{
	const int fd = open(path, O_WRONLY);
	ssize_t n;

	if (fd < 0) {
		return -1;
	}
	n = write(fd, data, len);
	close(fd);
	return (n == (ssize_t)len) ? 0 : -1;
}

static long read_long(const char *path)
{
	char buf[32];
	const int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0) {
		return -1;
	}
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) {
		return -1;
	}
	buf[n] = '\0';
	return strtol(buf, NULL, 10);
}

/* spidev with a big buffer, SPI0 on through the overlay, then the device node */
static int spi_up(void)
{
	struct stat st;
	long bufsiz;
	int i;

	bufsiz = read_long("/sys/module/spidev/parameters/bufsiz");
	if (bufsiz >= 0 && bufsiz < SPI_BUFSIZ && stat(SPI_DEV, &st) != 0) {
		if (system("rmmod spidev 2>/dev/null")) {
		}
		bufsiz = -1;
	}
	if (bufsiz < 0) {
		char cmd[64];

		snprintf(cmd, sizeof(cmd), "modprobe spidev bufsiz=%d 2>/dev/null", SPI_BUFSIZ);
		if (system(cmd)) {
		}
	}
	if (stat(SPI_DEV, &st) != 0) {
		FILE *f = fopen(OVL_FILE, "rb");
		char *dtbo = NULL;
		long len = 0;

		if (access("/sys/kernel/config/device-tree", F_OK) != 0) {
			mount("none", "/sys/kernel/config", "configfs", 0, NULL);
		}
		if (f) {
			fseek(f, 0, SEEK_END);
			len = ftell(f);
			fseek(f, 0, SEEK_SET);
			dtbo = (len > 0) ? (char *)malloc((size_t)len) : NULL;
			if (dtbo && fread(dtbo, 1, (size_t)len, f) != (size_t)len) {
				free(dtbo);
				dtbo = NULL;
			}
			fclose(f);
		}
		if (!dtbo) {
			pal_log("fdd: no %s\n", OVL_FILE);
			return -1;
		}
		mkdir(OVL_DIR, 0755);
		if (write_file(OVL_DIR "/dtbo", dtbo, (size_t)len) != 0) {
			pal_log("fdd: the SPI overlay was not applied\n");
		}
		free(dtbo);
		for (i = 0; i < 300 && stat(SPI_DEV, &st) != 0; i++) {
			usleep(10000);
		}
	}
	s_spi = open(SPI_DEV, O_RDWR);
	if (s_spi < 0) {
		pal_log("fdd: cannot open %s\n", SPI_DEV);
		return -1;
	}
	{
		uint8_t mode = SPI_MODE_0, bits = 8;
		uint32_t hz = SPI_HZ;

		ioctl(s_spi, SPI_IOC_WR_MODE, &mode);
		ioctl(s_spi, SPI_IOC_WR_BITS_PER_WORD, &bits);
		ioctl(s_spi, SPI_IOC_WR_MAX_SPEED_HZ, &hz);
	}
	bufsiz = read_long("/sys/module/spidev/parameters/bufsiz");
	s_spi_max = (bufsiz > 0) ? (uint32_t)bufsiz : 4096;
	if (s_spi_max < SPI_BUFSIZ) {
		pal_log("fdd: spidev buffer is %u bytes: a revolution will not fit in one transfer\n", s_spi_max);
	}
	return 0;
}

static void hw_close(void)
{
	size_t i;

	if (s_gpio) {
		for (i = 0; i < sizeof(s_outputs) / sizeof(s_outputs[0]); i++) {
			gpio_high(s_outputs[i]);
			gpio_mode(s_outputs[i], 0);
		}
	}
	if (s_spi >= 0) {
		close(s_spi);
		s_spi = -1;
	}
	free(s_ones);
	s_ones = NULL;
}

static int hw_open(void)
{
	const int fd = open("/dev/gpiomem", O_RDWR | O_SYNC);
	void *m;
	size_t i;

	if (fd < 0) {
		return 0;
	}
	m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (m == MAP_FAILED) {
		return 0;
	}
	s_gpio = (volatile uint32_t *)m;
	if (!board_present()) {
		munmap(m, 4096);
		s_gpio = NULL;
		return 0;
	}
	/* outputs: inactive (high) first, then driven */
	for (i = 0; i < sizeof(s_outputs) / sizeof(s_outputs[0]); i++) {
		gpio_high(s_outputs[i]);
		gpio_mode(s_outputs[i], 1);
	}
	if (spi_up() != 0) {
		hw_close();
		munmap(m, 4096);
		s_gpio = NULL;
		return 0;
	}
	s_ones = (uint8_t *)malloc(SPI_BUFSIZ);
	if (!s_ones) {
		hw_close();
		return 0;
	}
	memset(s_ones, 0xff, SPI_BUFSIZ);
	pal_log("fdd: 98FDD pHAT found, SPI %u Hz, buffer %u\n", SPI_HZ, s_spi_max);
	return 1;
}

static void hw_select(int line, int on)
{
	if (line >= 0 && line < HW_SEL_COUNT) {
		on ? gpio_low(s_sel_gpio[line]) : gpio_high(s_sel_gpio[line]);
	}
}

static void hw_motor(int on) { on ? gpio_low(G_MOTOR) : gpio_high(G_MOTOR); }
static void hw_side(int head) { head ? gpio_low(G_SIDE) : gpio_high(G_SIDE); }
static void hw_dens(int level) { level ? gpio_low(G_DENS) : gpio_high(G_DENS); }

static void hw_step(int inward)
{
	inward ? gpio_low(G_DIR) : gpio_high(G_DIR);
	hw_sleep(2);
	gpio_low(G_STEP);
	hw_sleep(4);
	gpio_high(G_STEP);
}

static int hw_inputs(void)
{
	const uint32_t v = s_gpio[GPLEV0];

	return (((v >> G_INDEX) & 1) ? HW_IN_INDEX : 0) | (((v >> G_TRK00) & 1) ? HW_IN_TRK00 : 0) |
	       (((v >> G_WPT) & 1) ? HW_IN_WPT : 0) | (((v >> G_READY) & 1) ? HW_IN_READY : 0);
}

/* watched without a break: the caller sleeps until shortly before the index it expects (fdd_drive.c) */
static uint64_t hw_wait_index(uint32_t timeout_us)
{
	const uint64_t end = hw_now() + timeout_us;
	int prev = gpio_in(G_INDEX);

	for (;;) {
		const int v = gpio_in(G_INDEX);
		const uint64_t t = hw_now();

		if (v && !prev) {
			return t;
		}
		prev = v;
		if (t >= end) {
			return 0;
		}
	}
}

/* one transfer: the whole revolution with no gap (the SPI core splits it only where the controller needs it) */
static int spi_message(const uint8_t *tx, uint8_t *rx, size_t bytes)
{
	struct spi_ioc_transfer x;

	if (bytes > s_spi_max || bytes > SPI_BUFSIZ) {
		return -1;
	}
	memset(&x, 0, sizeof(x));
	x.tx_buf = (unsigned long)(tx ? tx : s_ones);
	x.rx_buf = (unsigned long)rx;
	x.len = (uint32_t)bytes;
	x.speed_hz = SPI_HZ;
	x.bits_per_word = 8;
	return (ioctl(s_spi, SPI_IOC_MESSAGE(1), &x) < 0) ? -1 : 0;
}

static int hw_capture(uint8_t *buf, size_t bytes)
{
	return spi_message(NULL, buf, bytes);
}

static int hw_write(const uint8_t *bits, size_t bytes, uint64_t at)
{
	int r;

	if (at) {
		spin_until(at);
	}
	gpio_low(G_WGATE);
	r = spi_message(bits, NULL, bytes);
	gpio_high(G_WGATE);
	return r;
}

const fdd_hw_t fdd_hw_pi = {
	"98FDD pHAT", SPI_HZ, hw_open, hw_close, hw_select, hw_motor, hw_side, hw_dens, hw_step, hw_inputs,
	hw_wait_index, hw_capture, hw_write, hw_now, hw_sleep
};
