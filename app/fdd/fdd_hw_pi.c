/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * fdd_hw_pi.c - the FDD Link on the Pi's 40-pin header (fdd_hw.h).
 *
 * The lines are driven through /dev/gpiomem (BCM2837 registers). Two kinds of board:
 *  - v1.0/v1.1 (74LVC07): an output is made active by driving its GPIO low, "inactive" is the GPIO high; the board's
 *    10k pull-ups to 3.3V keep the lines inactive while the GPIOs are inputs;
 *  - v1.2 (2N7002, JLC basic parts only): the other way round, active = GPIO high; 10k pull-downs on the gates.
 * Which one is read at start-up from WGATE's GPIO while it is still an input (board_kind). When the program lets go of
 * the board every line goes back to an input. Inputs come through 74LVC14/74HC14 inverters on both: high at the GPIO =
 * active on the cable.
 *
 * RDATA (GPIO9) and WDATA (GPIO10) are SPI0 MISO and MOSI. SPI0 is not on at boot: when the board is found, the
 * program loads spidev with a buffer that holds a whole revolution and applies the firmware's spi0-0cs overlay through
 * configfs (pins 9/10/11 only; GPIO7/8 are not touched). Nothing on the boot partition is changed. */
#include <errno.h>
#include <pthread.h>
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
#include <sys/resource.h>
#include <sys/syscall.h>
#include <linux/spi/spidev.h>
#include "fdd_hw.h"
#include "pal.h"

#define SPI_HZ		8000000u
/* A write needs its reversals on the cells' edges only (1 us apart at the least, 2HD): 2 bits a cell, the pulse 500 ns.
 * A revolution is then about 42 KB (2DD 50 KB): one piece, the SPI never stops in the middle of a write. */
#define WRITE_HZ	2000000u
/* The controller counts a DMA transfer in 16 bits: the SPI core splits a longer one, and the clock stops between the
 * pieces for 40-60 us (measured; the bits after it come that much later).  Captures are cut here on purpose, each
 * piece starting with a mark, so that the stops can be measured. */
#define SEG		65500u
#define NSEG_MAX	(SPI_BUFSIZ / SEG + 1)
#define SPI_BUFSIZ	(1024 * 1024)
#define SPI_DEV		"/dev/spidev0.0"
#define OVL_DIR		"/sys/kernel/config/device-tree/overlays/98pi-fdd"
#define OVL_FILE	"/sd/overlays/spi0-0cs.dtbo"

/* GPIO numbers */
enum {
	G_DENS = 4, G_SPA = 17, G_SPB = 18, G_DS0 = 22, G_DS1 = 23, G_DS2 = 24, G_MOTOR = 25, G_DIR = 5, G_STEP = 6,
	G_WGATE = 12, G_SIDE = 16, G_INDEX = 27, G_TRK00 = 13, G_WPT = 19, G_READY = 26, G_WDATA = 10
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
static uint8_t *s_ones;				/* what MOSI sends while reading: the start mark, then 0 bits */
static uint8_t *s_wbuf;				/* a write: the start mark, then the bits */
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

static int s_inv;				/* 1: v1.2 board, an output is active with its GPIO high */

static void out_set(int g, int active)		/* an output line to the drive */
{
	(active ^ s_inv) ? gpio_low(g) : gpio_high(g);
}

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

/* ---- when does a transfer really start? ----
 * The time from the ioctl to the first SPI clock is not the same for every transfer (a large capture maps its buffer
 * first: hundreds of microseconds to milliseconds; a short write: tens), so it is measured.  Every transfer starts
 * with a mark on MOSI (= WDATA): 4 bytes of 1 bits, then 0 bits.  A thread watches the pin (its level reads back while
 * it belongs to the SPI) and notes when it falls: the transfer started 4 bytes before.  With the write gate off the
 * drive ignores WDATA.  A capture keeps sending 0 bits after the mark, so that a watcher held up for a moment still
 * sees the line low; how sure the time is = from the last time it saw the line high.  Each piece of a capture (SEG)
 * starts with a mark too: the watcher sleeps until shortly before the next one is due and times it the same way.
 * A write's mark ends in 2 bytes of 1 bits instead (WDATA at rest), and the same thread turns the write gate on as
 * they begin: the drive is writing before the first bit comes, and the first reversal is an edge of its own. */
#define MARK_HIGH_US	16			/* the mark's 1 bits: long enough to be seen by a watcher held up a moment */
#define MARK_HIGH	(MARK_HIGH_US * WRITE_HZ / 8000000u)	/* bytes of a write's mark */
#define CMARK_HIGH	(MARK_HIGH_US * SPI_HZ / 8000000u)	/* bytes of a capture's mark */
#define WREST		2			/* a write's mark: bytes of 1 bits after the fall, the write gate on */
#define MARK_BYTES	(MARK_HIGH + 2 + WREST)
#define SURE_US		5			/* the fall seen within this of the last high: the time is good */
#define WATCH_US	300000			/* the longest the watch for the first mark lasts */
#define WATCH_CPU	1
/* An index rise taken only when the low was seen at most this before it.  The drive's thread is on core 0, which
 * takes the board's interrupts: with the machine running, 5 us turned down nearly every index and the drive looked
 * empty.  25 us late moves a write by as much at the most: inside gap 2 */
#define INDEX_SURE_US	25
#define LEAD_US		2000			/* awake this long before the next piece's mark is due */
#define STOP_MAX_US	3000			/* a stop between pieces longer than this: not believed */
#define STOP_US		50			/* a stop that could not be measured is taken to be this long */

static uint32_t byte_us(uint32_t hz) { return 8u * 1000000u / hz; }
static uint32_t byte_ns(uint32_t hz) { return (uint32_t)(8000000000ull / hz); }

/* The SPI clock is the core clock (400 MHz) over an even number (the driver rounds the divider up, then up to even):
 * the clock that comes out nearest to `hz`, and the number to ask for so that the driver makes exactly it */
#define CORE_HZ		400000000u
static uint32_t spi_clock(uint32_t hz)
{
	uint32_t div = (uint32_t)(((uint64_t)CORE_HZ + hz) / (2ull * hz)) * 2;

	if (div < 2) {
		div = 2;
	}
	return (CORE_HZ + div - 1) / div;
}

static pthread_t s_watch;
static pthread_mutex_t s_wlk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_wcv = PTHREAD_COND_INITIALIZER;
static volatile unsigned s_wask, s_wgo, s_wfin;	/* generations: asked, watching, finished */
static volatile int s_wquit, s_watching, s_wnmark, s_wgated;
static volatile uint64_t s_wgate_by;		/* the write gate on only for a fall seen surely by then (0: no gate) */
static volatile uint32_t s_wbyte;		/* nanoseconds a byte of the transfer watched */
static volatile uint64_t s_wedge[NSEG_MAX];	/* the fall of each piece's mark (0: not seen, or not sure when) */
/* ioctl to first clock of a write: the least of the last few measured.  A write that starts later than planned
 * lands later in the gap before the data (harmless); one planned on a delay that turned out shorter lands early, on
 * what is before it.  So one slow transfer must not make the next ones start early. */
#define WLAT_N		8
static uint32_t s_wlats[WLAT_N], s_wlat;
static int s_wlat_i, s_wlat_real;

static void wlat_note(uint32_t us)
{
	int i;

	/* the first measure at start-up (transfers with nothing before them) comes out near 0 against 40-45 us for a
	 * real write (measured): it only sets the first write, late; the first real one replaces it everywhere */
	if (!s_wlat_real) {
		s_wlat_real = 1;
		for (i = 0; i < WLAT_N; i++) {
			s_wlats[i] = us;
		}
	}
	s_wlats[s_wlat_i] = us;
	s_wlat_i = (s_wlat_i + 1) % WLAT_N;
	s_wlat = s_wlats[0];
	for (i = 1; i < WLAT_N; i++) {
		if (s_wlats[i] < s_wlat) {
			s_wlat = s_wlats[i];
		}
	}
}

static void *watch_main(void *arg)
{
	(void)arg;
	/* the most a normal thread gets: with the machine running on the other cores a watcher put aside for a moment
	 * missed the mark (the capture then thrown away; three in a row and the read failed).  Not a real-time policy:
	 * spinning at one it kept the SPI's own thread from running and the board hung (2026-12-03) */
	if (setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -20)) {
	}
	pthread_mutex_lock(&s_wlk);
	for (;;) {
		uint64_t edge[NSEG_MAX], base = 0;
		unsigned gen;
		int m, nmark;
		uint64_t gate_by;
		uint32_t bu, seg_us;

		while (s_wask == s_wfin && !s_wquit) {
			pthread_cond_wait(&s_wcv, &s_wlk);
		}
		if (s_wquit) {
			break;
		}
		gen = s_wask;
		nmark = s_wnmark;
		gate_by = s_wgate_by;
		bu = s_wbyte;
		seg_us = (uint32_t)((uint64_t)SEG * bu / 1000u);
		s_wgo = gen;
		pthread_mutex_unlock(&s_wlk);
		for (m = 0; m < nmark; m++) {
			uint64_t end, t = 0, high = 0, now = hw_now();

			if (m == 0) {
				end = now + WATCH_US;
			}
			else {
				const uint64_t due = base + seg_us;

				if (due > now + LEAD_US) {
					hw_sleep((uint32_t)(due - LEAD_US - now));
				}
				end = due + STOP_MAX_US;
				now = hw_now();
			}
			while (!gpio_in(G_WDATA) && now < end) {	/* the line rests low before the mark */
				now = hw_now();
			}
			while (now < end) {
				now = hw_now();
				if (!gpio_in(G_WDATA)) {
					t = now;
					break;
				}
				high = now;
			}
			/* the gate: only when the fall's time is sure and not later than the caller allows.  A watcher put aside
			 * for a millisecond saw it late: the gate then went on in the middle of the bits, or the bits came late
			 * enough to reach the next sector's ID.  Not written then; the caller writes it again */
			if (m == 0 && t && gate_by && high && t - high <= SURE_US && t <= gate_by) {
				spin_until(t + (2 * bu + 999) / 1000);
				out_set(G_WGATE, 1);
				s_wgated = 1;
			}
			edge[m] = (t && high && t - high <= SURE_US) ? t : 0;
			if (!t && m == 0) {
				break;
			}
			base = t ? t : base + seg_us + STOP_US;
		}
		for (; m < nmark; m++) {
			edge[m] = 0;
		}
		pthread_mutex_lock(&s_wlk);
		for (m = 0; m < nmark; m++) {
			s_wedge[m] = edge[m];
		}
		s_wfin = gen;
		pthread_cond_broadcast(&s_wcv);
	}
	pthread_mutex_unlock(&s_wlk);
	return NULL;
}

/* 0: watching; -1: the watcher did not start (the transfer then goes unmeasured) */
static int watch_arm(uint64_t gate_by, int nmark, uint32_t hz)
{
	const uint64_t end = hw_now() + 20000;
	unsigned gen;

	pthread_mutex_lock(&s_wlk);
	if (s_wask != s_wfin) {				/* the one before still running: wait for it */
		struct timespec ts;

		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += 1;
		while (s_wask != s_wfin) {
			if (pthread_cond_timedwait(&s_wcv, &s_wlk, &ts) != 0) {
				pthread_mutex_unlock(&s_wlk);
				return -1;
			}
		}
	}
	s_wedge[0] = 0;
	s_wgate_by = gate_by;
	s_wgated = 0;
	s_wnmark = (nmark < 1) ? 1 : (nmark > (int)NSEG_MAX ? (int)NSEG_MAX : nmark);
	s_wbyte = byte_ns(hz);
	gen = ++s_wask;
	pthread_cond_broadcast(&s_wcv);
	pthread_mutex_unlock(&s_wlk);
	while (s_wgo != gen) {
		if (hw_now() > end) {
			return -1;
		}
	}
	return 0;
}

/* after the transfer: when each piece's first bit went out (0: not known); the first one returned */
static uint64_t watch_done(uint64_t *piece, int n)
{
	struct timespec ts;
	uint64_t e = 0;
	int i;

	pthread_mutex_lock(&s_wlk);
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += 1;
	while (s_wask != s_wfin) {
		if (pthread_cond_timedwait(&s_wcv, &s_wlk, &ts) != 0) {
			break;
		}
	}
	for (i = 0; i < n; i++) {
		piece[i] = (s_wask == s_wfin && s_wedge[i]) ? s_wedge[i] - MARK_HIGH_US : 0;
	}
	if (s_wask == s_wfin && s_wedge[0]) {
		e = s_wedge[0] - MARK_HIGH_US;
	}
	pthread_mutex_unlock(&s_wlk);
	return e;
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

/* Which board: WGATE's GPIO, an input, read once with the Pi's pull-up (about 50k) and once with its pull-down.  The
 * board's 10k wins both times: v1.0/v1.1 pull it up to 3.3V (1, 1), v1.2 down to GND through the 2N7002's gate
 * pull-down (0, 0; about 0.55V with the pull-up on, below the 2N7002's 1V threshold: nothing goes out to the drive).
 * Returns 1 for v1.2.  (1, 0) = nothing on the pin: taken as v1.0, the way the program drove it before */
static int board_kind(void)
{
	int up, down;

	gpio_mode(G_WGATE, 0);
	gpio_pull(1u << G_WGATE, 2);
	usleep(1000);
	up = gpio_in(G_WGATE);
	gpio_pull(1u << G_WGATE, 1);
	usleep(1000);
	down = gpio_in(G_WGATE);		/* left with the pull-down GPIO12 has from reset */
	if (up != down) {
		pal_log("fdd: WGATE reads %d with the pull-up, %d with the pull-down: taken as a v1.0 board\n", up, down);
	}
	return !up && !down;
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
			out_set(s_outputs[i], 0);
			gpio_mode(s_outputs[i], 0);
		}
	}
	if (s_spi >= 0) {
		close(s_spi);
		s_spi = -1;
	}
	if (s_watching) {
		pthread_mutex_lock(&s_wlk);
		s_wquit = 1;
		pthread_cond_signal(&s_wcv);
		pthread_mutex_unlock(&s_wlk);
		pthread_join(s_watch, NULL);
		s_watching = 0;
		s_wquit = 0;
	}
	free(s_ones);
	s_ones = NULL;
	free(s_wbuf);
	s_wbuf = NULL;
}

static int spi_message(const uint8_t *tx, uint8_t *rx, size_t bytes, uint32_t hz);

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
	/* a program that ended without hw_close (killed) leaves its outputs driven: a drive kept selected answers on the
	 * inputs and the board looks absent.  Let them go first (as inputs the board's resistors hold them inactive) */
	for (i = 0; i < sizeof(s_outputs) / sizeof(s_outputs[0]); i++) {
		gpio_mode(s_outputs[i], 0);
	}
	usleep(1000);
	if (!board_present()) {
		munmap(m, 4096);
		s_gpio = NULL;
		return 0;
	}
	s_inv = board_kind();
	/* outputs: inactive first, then driven */
	for (i = 0; i < sizeof(s_outputs) / sizeof(s_outputs[0]); i++) {
		out_set(s_outputs[i], 0);
		gpio_mode(s_outputs[i], 1);
	}
	if (spi_up() != 0) {
		hw_close();
		munmap(m, 4096);
		s_gpio = NULL;
		return 0;
	}
	s_ones = (uint8_t *)malloc(SPI_BUFSIZ);
	s_wbuf = (uint8_t *)malloc(SPI_BUFSIZ);
	if (!s_ones || !s_wbuf || pthread_create(&s_watch, NULL, watch_main, NULL) != 0) {
		hw_close();
		return 0;
	}
	/* Its own core, away from the machine's: those threads run real-time (main.c: 3 the machine, 2 the sound) and a
	 * watcher that the scheduler put there waited for them about 1.5 ms at a time, the mark passing unseen.  Core 1
	 * holds only the screen's ordinary thread; the drive's thread is on 0 */
	pal_thread_setup(s_watch, WATCH_CPU, 0);
	s_watching = 1;
	memset(s_ones, 0x00, SPI_BUFSIZ);
	for (i = 0; i < SPI_BUFSIZ; i += SEG) {
		memset(s_ones + i, 0xff, CMARK_HIGH);
	}
	/* a first measure of a write's delay (a sector's size), with the write gate left off */
	{
		uint64_t c, s, p1;
		uint32_t lat = 0;

		memset(s_wbuf, 0x00, 4096);
		memset(s_wbuf, 0xff, MARK_HIGH);
		for (i = 0; i < 4; i++) {
			s = 0;
			c = hw_now();
			if (watch_arm(0, 1, WRITE_HZ) == 0) {
				c = hw_now();
				spi_message(s_wbuf, NULL, 4096, WRITE_HZ);
				s = watch_done(&p1, 1);
			}
			if (s > c && (!lat || s - c < lat)) {
				lat = (uint32_t)(s - c);
			}
		}
		for (i = 0; i < WLAT_N; i++) {
			s_wlats[i] = lat;
		}
		s_wlat = lat;
		s_wlat_real = 0;
	}
	pal_log("fdd: FDD Link %s found, SPI %u Hz, buffer %u\n", s_inv ? "v1.2" : "v1.0", SPI_HZ, s_spi_max);
	return 1;
}

static void hw_select(int line, int on)
{
	if (line >= 0 && line < HW_SEL_COUNT) {
		out_set(s_sel_gpio[line], on);
	}
}

static void hw_motor(int on) { out_set(G_MOTOR, on); }
static void hw_side(int head) { out_set(G_SIDE, head); }
static void hw_dens(int level) { out_set(G_DENS, level); }

static void hw_step(int inward)
{
	out_set(G_DIR, inward);
	hw_sleep(2);
	out_set(G_STEP, 1);
	hw_sleep(4);
	out_set(G_STEP, 0);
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
	uint64_t low = 0;

	for (;;) {
		const int v = gpio_in(G_INDEX);
		const uint64_t t = hw_now();

		/* a rise only when the low was seen just before it: after the thread was put aside the time is not the
		 * index's, and a write placed from it would land elsewhere; the next turn's is taken instead */
		if (v && !prev && low && t - low <= INDEX_SURE_US) {
			return t;
		}
		if (!v) {
			low = t;
		}
		prev = v;
		if (t >= end) {
			return 0;
		}
	}
}

/* one message, in pieces of SEG (the clock stops between them) */
static int spi_message(const uint8_t *tx, uint8_t *rx, size_t bytes, uint32_t hz)
{
	struct spi_ioc_transfer x[NSEG_MAX];
	size_t off;
	int n = 0;

	if (bytes > s_spi_max || bytes > SPI_BUFSIZ) {
		return -1;
	}
	memset(x, 0, sizeof(x));
	for (off = 0; off < bytes && n < (int)NSEG_MAX; off += SEG, n++) {
		x[n].tx_buf = (unsigned long)((tx ? tx : s_ones) + off);
		x[n].rx_buf = rx ? (unsigned long)(rx + off) : 0;
		x[n].len = (uint32_t)((bytes - off < SEG) ? bytes - off : SEG);
		x[n].speed_hz = hz;
		x[n].bits_per_word = 8;
	}
	return (ioctl(s_spi, SPI_IOC_MESSAGE(n), x) < 0) ? -1 : 0;
}

static int hw_capture(uint8_t *buf, size_t bytes, uint64_t *start, uint32_t *pause_us)
{
	const int n = (int)((bytes + SEG - 1) / SEG);
	const int w = watch_arm(0, n, SPI_HZ);
	uint64_t piece[NSEG_MAX];
	uint32_t known = 0;
	int r, k, nk = 0;

	r = spi_message(NULL, buf, bytes, SPI_HZ);
	*start = 0;
	memset(piece, 0, sizeof(piece));
	if (w == 0) {
		*start = watch_done(piece, n);
	}
	/* the stops: from the pieces' starts; one not measured is taken to be like the others */
	for (k = 1; k < n; k++) {
		pause_us[k - 1] = 0;
		if (piece[k] && piece[k - 1] && piece[k] - piece[k - 1] >= SEG * byte_us(SPI_HZ) &&
		    piece[k] - piece[k - 1] - SEG * byte_us(SPI_HZ) <= STOP_MAX_US) {
			pause_us[k - 1] = (uint32_t)(piece[k] - piece[k - 1] - SEG * byte_us(SPI_HZ));
			known += pause_us[k - 1];
			nk++;
		}
		else {
			piece[k] = 0;
		}
	}
	for (k = 1; k < n; k++) {
		if (!piece[k]) {
			pause_us[k - 1] = nk ? known / (uint32_t)nk : STOP_US;
		}
	}
	return r;
}

/* the first of `bits` reaches the drive at `at` (as near as the measured delay allows); the write gate is on from
 * then to the end.  Nothing is written when the start comes more than `late_us` after `at`, or its time is not sure */
#define ARM_US		300			/* the watcher woken this long before the transfer: the less it waits, the less
						 * it is put aside (it waited milliseconds for a sector late in the turn) */
static int hw_write(const uint8_t *bits, size_t bytes, uint64_t at, uint32_t late_us, uint32_t whz)
{
	/* another clock than WRITE_HZ (a drive of one speed writing a disk made for the other): the mark's 1 bits
	 * still at least MARK_HIGH_US long, the times below from the clock that really comes out */
	const uint32_t hz = whz ? spi_clock(whz) : WRITE_HZ;
	const uint32_t mhigh = whz ? (uint32_t)(((uint64_t)MARK_HIGH_US * hz + 7999999u) / 8000000u) : MARK_HIGH;
	const uint32_t mbytes = mhigh + 2 + WREST;
	const uint32_t mark_us = (uint32_t)((uint64_t)mbytes * byte_ns(hz) / 1000u);
	const uint32_t mhigh_us = (uint32_t)((uint64_t)mhigh * byte_ns(hz) / 1000u);
	const uint64_t call_at = (at > mark_us + s_wlat) ? at - mark_us - s_wlat : 0;
	const uint64_t gate_by = (at > mark_us) ? at - mark_us + mhigh_us + late_us : ~(uint64_t)0;
	uint64_t call, s, p1;
	int r;

	if (bytes + mbytes > SEG) {
		return -1;
	}
	memset(s_wbuf, 0xff, mbytes);
	memset(s_wbuf + mhigh, 0x00, 2);
	if (s_inv) {
		/* v1.2: MOSI high = a pulse on the cable.  The mark stays as it is (the watcher times its fall), what comes
		 * after it is turned over: WDATA at rest = 0 bits */
		size_t k;

		memset(s_wbuf + mhigh + 2, 0x00, WREST);
		for (k = 0; k < bytes; k++) {
			s_wbuf[mbytes + k] = (uint8_t)~bits[k];
		}
	}
	else {
		memcpy(s_wbuf + mbytes, bits, bytes);
	}
	if (call_at > ARM_US) {
		spin_until(call_at - ARM_US);
	}
	if (watch_arm(gate_by, 1, hz) != 0) {
		return -1;		/* nothing to turn the write gate on with the bits: not written */
	}
	spin_until(call_at);
	call = hw_now();
	r = spi_message(s_wbuf, NULL, bytes + mbytes, hz);
	s = watch_done(&p1, 1);
	out_set(G_WGATE, 0);
	if (s) {
		s = s + MARK_HIGH_US - mhigh_us;	/* watch_done() takes the mark's 1 bits as MARK_HIGH_US long */
	}
	if (s && s > call && s - call < 5000) {
		wlat_note((uint32_t)(s - call));
	}
	return (r == 0 && s_wgated) ? 0 : -1;
}

const fdd_hw_t fdd_hw_pi = {
	"FDD Link", SPI_HZ, WRITE_HZ, SEG, hw_open, hw_close, hw_select, hw_motor, hw_side, hw_dens, hw_step, hw_inputs,
	hw_wait_index, hw_capture, hw_write, hw_now, hw_sleep
};
