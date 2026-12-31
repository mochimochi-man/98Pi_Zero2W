/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * fdd_drive.h - the real floppy drives on the FDD Link (up to two), run by a thread of their own.
 *
 * The machine (fdd_phys.c) never waits for a drive: it asks for a track and gets it from the cache, or FDR_NOTREADY
 * (the read is queued; fdr_poll() says when something arrived). Writes and formats change the cache at once and go to
 * the disk from a queue, in order; every track written is read back and compared. The PC link (fdd_link.c) uses the
 * same queue and waits for its answers (fdr_sync_*).
 *
 * A drive number here is the physical drive: 0 = the first one found on the cable, 1 = the second. */
#ifndef FDD_DRIVE_H
#define FDD_DRIVE_H

#include <stddef.h>
#include <stdint.h>
#include "flux.h"
#include "fdd_hw.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FDR_DRIVES	2
#define FDR_TRACKS	168

enum { FDR_OK = 0, FDR_NOTREADY = 1, FDR_NODISK = -1, FDR_ERROR = -2, FDR_PROTECT = -3, FDR_NODRIVE = -4 };
enum { FDR_RPM360 = 0, FDR_RPM300 = 1 };	/* the speed the drive is set to (same numbers as FM_ROT_*) */

/* start / stop: board found and thread running = 1 */
int	fdr_start(const fdd_hw_t *hw);
void	fdr_stop(void);				/* writes done, motors off, board let go */
int	fdr_board(void);
int	fdr_probed(void);			/* the drives have been looked for */
int	fdr_count(void);			/* drives found */
const char *fdr_line_name(int drv);		/* "DS0" ... */

/* disk state, as last seen by the thread */
int	fdr_disk_in(int drv);			/* 1 yes, 0 no, -1 not known yet */
int	fdr_protected(int drv);
uint32_t fdr_changes(int drv);			/* counts disk changes (and fdr_forget) */
int	fdr_busy(void);				/* writes still queued or being made */
void	fdr_wait_idle(void);			/* until every queued write is on the disk */
void	fdr_forget(int drv);			/* drop the cached tracks: the disk may have been changed */

/* ---- the machine's view (never blocks) ---- */

/* What a track holds: copied out under the lock. data: sector k at sec[k].off. */
typedef struct {
	int		nsec;
	fx_sector_t	sec[FX_MAX_SECT];
	uint32_t	rev_us;
	uint32_t	cell_ns;
	uint8_t		media_2hd;		/* the data rate is a 2HD one (cell about 1 us) */
	uint8_t		nalt[FX_MAX_SECT];	/* data with a bad CRC read differently: that many more copies at alt_off */
	uint32_t	alt_off[FX_MAX_SECT];
} fdr_trackinfo_t;

/* FDR_OK (info filled), FDR_NOTREADY (queued), FDR_NODISK (no disk / drive), FDR_ERROR */
int	fdr_track(int drv, int cyl, int head, int rot, fdr_trackinfo_t *info);
int	fdr_sector_data(int drv, int cyl, int head, int idx, uint8_t *dst, size_t cap);
int	fdr_diag(int drv, int cyl, int head, int ncode, uint8_t *out, size_t cap, int *crc_bad);
/* the sector (index into the cached track) gets new data / marks now; the disk gets them from the queue */
int	fdr_write_sector(int drv, int cyl, int head, int idx, const uint8_t *src, size_t len, int deleted);
/* the track is formatted (reads of it wait until it is on the disk); dd: double density media (250 kbit/s), gap3 0 = usual */
int	fdr_format(int drv, int cyl, int head, int rot, int dd, int fm, const fx_fmt_sector_t *s, int nsect, int gap3);
/* something the machine waited for arrived since the last call (then fdc_resume) */
int	fdr_poll(void);

/* ---- the PC link's view (blocks until done) ---- */
#define FDR_READ_FRESH	0x01		/* read the disk now, not the cache */
#define FDR_READ_NOKEEP	0x02		/* a track not cached before is not kept after (a disk image is made of it) */
int	fdr_sync_read(int drv, int cyl, int head, int rot, int flags, fdr_trackinfo_t *info, uint8_t *data, size_t cap,
		      uint8_t *raw, size_t raw_cap, size_t *raw_len);
int	fdr_sync_write(int drv, int cyl, int head, int rot, uint8_t c, uint8_t h, uint8_t r, uint8_t n, int deleted,
		       const uint8_t *data, size_t len);
int	fdr_sync_format(int drv, int cyl, int head, int rot, int dd, int fm, const fx_fmt_sector_t *s, int nsect, int gap3);
void	fdr_motor_off(void);
void	fdr_set_motor(int on);			/* the machine's motor line (94h bit 3): the motor turns while on */
int	fdr_ready(int drv);			/* READY: 1 / 0, -1 not known (motor off or coming up) */

#ifdef __cplusplus
}
#endif

#endif
