/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * fdd_hw.h - what the drive manager (fdd_drive.c) asks of the FDD Link: the lines of the 34-pin cable and the SPI
 * port. fdd_hw_pi.c drives the board; fdd_hw_sim.c is a pair of drives in memory (tests, pc98run).
 *
 * Every call is made from the drive manager's thread only. Times are microseconds of the board's monotonic clock. */
#ifndef FDD_HW_H
#define FDD_HW_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* drive select lines of the cable, in the order the drives are looked for */
enum { HW_SEL_DS0, HW_SEL_DS1, HW_SEL_DS2, HW_SEL_COUNT };

/* inputs (1 = active) */
#define HW_IN_INDEX	0x01
#define HW_IN_TRK00	0x02
#define HW_IN_WPT	0x04
#define HW_IN_READY	0x08			/* pin 34: READY (PC-98 drives) or DISK CHANGE (PC drives) */

typedef struct {
	const char *name;
	uint32_t spi_hz;			/* the sample clock of a capture */
	uint32_t write_hz;			/* the bit clock of a write (a reversal: about 250-500 ns of 0 bits) */
	/* The SPI sends at most `seg` bytes in one go: between pieces its clock stops for some tens of microseconds. A
	 * capture is taken in pieces of `seg` and says how long each stop was; a write must fit in one piece. */
	uint32_t seg;
	int	(*open)(void);			/* 1: the board is there and ready, 0: not */
	void	(*close)(void);			/* every output let go (inactive) */
	void	(*select)(int line, int on);
	void	(*motor)(int on);		/* pin 16 (MOTOR / MOTEB) */
	void	(*side)(int head);
	void	(*dens)(int level);		/* pin 2: 0 = inactive (high on the cable), 1 = active (low) */
	void	(*step)(int inward);		/* one step pulse (direction set first); the caller waits the step time */
	int	(*inputs)(void);		/* HW_IN_* */
	/* Wait for the start of the next index pulse; its time, or 0 after timeout_us without one. */
	uint64_t (*wait_index)(uint32_t timeout_us);
	/* Receive `bytes` of RDATA at spi_hz from now on (1 = a pulse); *start = the time of the first sample (0: not
	 * known); pause_us[k] = how long the clock stood still before byte (k + 1) * seg, for the (bytes - 1) / seg
	 * stops (the pulses then are not seen). 0 ok. */
	int	(*capture)(uint8_t *buf, size_t bytes, uint64_t *start, uint32_t *pause_us);
	/* Send `bytes` (at `hz`, 0: write_hz; 0 bits = reversal pulses) with the write gate on, the first bit at time
	 * `at` (past: as soon as it can), write gate off. Not written (-1) when it would start more than `late_us` after
	 * `at` or when its start could not be timed, or it does not fit in one piece. 0 written. */
	int	(*write)(const uint8_t *bits, size_t bytes, uint64_t at, uint32_t late_us, uint32_t hz);
	uint64_t (*now)(void);
	void	(*sleep)(uint32_t us);
} fdd_hw_t;

extern const fdd_hw_t fdd_hw_pi;

/* The simulated board: drive `drive` (0/1 on select lines DS0/DS1) holds the floppy image `path` (raw 2HD/2DD
 * images: HDM, XDF, IMG ... by size), or no disk (NULL). Must be set before open(). */
extern const fdd_hw_t fdd_hw_sim;
int	fdd_hw_sim_insert(int drive, const char *path, int write_protect);
void	fdd_hw_sim_eject(int drive);
int	fdd_hw_sim_save(int drive, const char *path);	/* the disk as it is now, as a raw image (tests) */
void	fdd_hw_sim_set_latency(uint32_t us, uint32_t jitter_us);	/* a capture's delay from the call to the SPI clock */

#ifdef __cplusplus
}
#endif

#endif
