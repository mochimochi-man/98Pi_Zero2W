/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * fdd_phys.c - a real drive (fdd_drive.c) in the machine's FDD1 / FDD2, through the media model's backend calls
 * (core/media/fdmedia.h), as the image files and the FTK captures are.
 *
 * The controller asks for a track; a track not cached yet is FM_E_NOTREADY and the command waits (fdc_waiting) until
 * fdd_phys_tick() sees it arrive and calls fdc_resume(). The speed the drive is set to follows the controller's
 * setting (2HD 360 rpm / 1.44 MB 300 rpm / 2DD): the settings come with the compatibility question that comes before
 * each track. A disk recorded at another data rate than the controller is set for shows no sectors, as on the machine.
 *
 * A WRITE DATA comes as write_data() followed by set_marks() (normal or deleted mark): the sector goes to the drive
 * manager's queue at the second call. */
#include <compiler.h>
#include <pc98.h>
#include <devices.h>
#include <media/fdmedia.h>
#include <media/drives.h>
#include <util/pcstr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "fdd_drive.h"
#include "fdd_phys.h"
#include "pal.h"

#define PH_DRIVES	2
#define DOOR_FRAMES	30
/* A PC-9801's drives turn all the time and answer a read within about 0.3 s; its BIOS gives up on a command after
 * about 0.85 s (then resets the controller and reads again without a seek: "wrong cylinder").  A real drive here stops
 * when idle and takes 1-2.5 s to come up, so a command held longer than STALL_AFTER_US stops the machine's time until
 * the track is in (fdd_phys_stalled); STALL_MAX_US lets it go on if the drive never answers. */
#define STALL_AFTER_US	600000u
#define STALL_MAX_US	20000000u

typedef struct {
	int		pdrv;			/* real drive 0/1, -1 none */
	fm_disk_t	*disk;
	fm_cfg_t	cfg;
	int		cfg_set;
	uint32_t	changes;
	int		door_frames;		/* > 0: the door is shown open for that many frames */
	int		nodisk;			/* 1: no disk found (the door is opened at the next tick), 2: shown open */
	uint32_t	ahead;			/* fdr_changes() + 1 when track 0 was read ahead for the disk (0: not yet) */
	int		ready;			/* the drive's READY as given to the machine: 1 / 0, -1 not yet */
	uint8_t		wbuf[FX_SECT_MAX_LEN];	/* write_data, waiting for set_marks */
	int		widx, wcyl, whead;
	size_t		wlen;
} Slot;

static Slot s_slot[PH_DRIVES] = { { .pdrv = -1 }, { .pdrv = -1 } };
static int s_running, s_init;
static fdr_trackinfo_t s_info, s_ahead_info;
static const fm_cfg_t s_default_cfg = { FM_MEDIA_2HD, FM_ROT_360 };	/* before the controller has set a drive */

static Slot *slot_of(const fm_disk_t *d)
{
	const int i = (int)(intptr_t)d->priv;

	return (i >= 0 && i < PH_DRIVES) ? &s_slot[i] : NULL;
}

static int rot_of(const fm_cfg_t *c)
{
	return (c->media == FM_MEDIA_2HD && c->hd_rot == FM_ROT_360) ? FDR_RPM360 : FDR_RPM300;
}

/* the cell the disk was really recorded with: the measured time of the data fields (the decoder's estimate leans long) */
static uint32_t true_cell(const fdr_trackinfo_t *t)
{
	uint32_t best = 0;
	int k;

	for (k = 0; k < t->nsec; k++) {
		const fx_sector_t *s = &t->sec[k];

		if (!s->fm && s->data_ns && s->len) {
			const uint32_t c = (uint32_t)((uint64_t)s->data_ns / ((uint64_t)s->len * 16u));

			if (!best || c < best) {
				best = c;
			}
		}
	}
	return best ? best : t->cell_ns;
}

static void door_open(Slot *s, int drv, int frames)
{
	if (s->door_frames <= 0) {
		drv_fd_door(drv, 1);
		fdc_drive_changed(drv, 0);
	}
	s->door_frames = frames;
}

/* ---- the backend ---- */

static void ph_close(fm_disk_t *d) { (void)d; }
static int ph_flush(fm_disk_t *d) { (void)d; return FM_OK; }

static int ph_compat(const fm_disk_t *d, const fm_cfg_t *cfg)
{
	Slot *s = slot_of(d);

	if (s && (!s->cfg_set || rot_of(&s->cfg) != rot_of(cfg) || s->cfg.media != cfg->media)) {
		s->cfg = *cfg;
		s->cfg_set = 1;
		((fm_disk_t *)d)->cur_valid = 0;	/* the track cached for another speed is not the one now */
	}
	return 1;
}

static void ph_geometry(const fm_disk_t *d, fm_geom_t *g)
{
	(void)d;
	g->media = FM_MEDIA_2HD;
	g->hd_rot = FM_ROT_360;
	g->uniform = 0;
	g->tracks = 160;
}

static int ph_load_track(fm_disk_t *d, int cyl, int head, fm_track_t *out)
{
	Slot *s = slot_of(d);
	fm_cfg_t cfg;
	uint32_t want, cell;
	int r, i, n;

	if (!s || s->pdrv < 0) {
		return -1;
	}
	if (!s->cfg_set) {
		s->cfg.media = FM_MEDIA_2HD;
		s->cfg.hd_rot = FM_ROT_360;
		s->cfg_set = 1;
	}
	cfg = s->cfg;
	r = fdr_track(s->pdrv, cyl, head, rot_of(&cfg), &s_info);
	d->protect = fdr_protected(s->pdrv);
	if (r == FDR_NOTREADY) {
		return FM_E_NOTREADY;
	}
	if (r == FDR_NODISK) {
		if (!s->nodisk) {
			s->nodisk = 1;		/* not from inside a command: fdd_phys_tick() opens the door */
		}
		return -1;
	}
	if (r != FDR_OK) {
		return -1;
	}
	/* a data rate the controller is not set for: no ID is seen (a 1.2 MB disk read in the 1.44 MB mode) */
	want = (cfg.media == FM_MEDIA_2HD) ? 1000 : 2000;
	cell = true_cell(&s_info);
	/* on the time of the turn the disk is made for: a drive of one speed reads a 360 rpm disk at 300 rpm, its cells
	 * 1.2 times as long, and the controller (set for 360 rpm) reads that disk */
	if (cell && s_info.rev_us) {
		cell = (uint32_t)((uint64_t)cell * (rot_of(&cfg) == FDR_RPM360 ? 166667u : 200000u) / s_info.rev_us);
	}
	n = (cell && (cell * 100 < want * 92 || cell * 100 > want * 108)) ? 0 : s_info.nsec;
	if (n > FM_MAX_SECTORS) {
		n = FM_MAX_SECTORS;
	}
	out->nsect = n;
	out->media = cfg.media;
	out->hd_rot = cfg.hd_rot;
	out->rev_us = s_info.rev_us;
	out->byte_ns = 0;
	for (i = 0; i < n; i++) {
		const fx_sector_t *p = &s_info.sec[i];
		fm_sector_t *o = &out->sec[i];

		memset(o, 0, sizeof(*o));
		o->c = p->c;
		o->h = p->h;
		o->r = p->r;
		o->n = p->n;
		o->fm = p->fm;
		o->id_crc_ok = p->id_ok;
		o->data_crc_ok = p->data_ok;
		o->deleted = p->deleted;
		o->no_data = p->no_data;
		o->rot = FM_ROT_ANY;
		o->data_len = p->len;
		o->data_ns = p->data_ns;
		o->data_offset_ns = p->data_offset_ns;
		if (!o->data_offset_ns && !p->fm && !p->no_data && p->dam_gap != 255) {
			o->data_offset_ns = (22u + p->dam_gap) * p->byte_ns;
		}
		o->pos_us = p->pos_us;
		o->tag = (uint32_t)i;
		if (p->byte_ns && (!out->byte_ns || !p->fm)) {
			out->byte_ns = p->fm ? p->byte_ns / 2 : p->byte_ns;
		}
	}
	if (!out->rev_us) {
		out->rev_us = fm_media_rev_us(cfg.media, cfg.hd_rot);
	}
	if (!out->byte_ns) {
		out->byte_ns = fm_media_byte_ns(cfg.media, cfg.hd_rot);
	}
	return 0;
}

static int ph_read_data(fm_disk_t *d, const fm_track_t *t, int idx, uint8_t *dst, size_t cap)
{
	Slot *s = slot_of(d);

	return (s && s->pdrv >= 0) ? fdr_sector_data(s->pdrv, t->cyl, t->head, idx, dst, cap) : -1;
}

static int ph_write_data(fm_disk_t *d, const fm_track_t *t, int idx, const uint8_t *src, size_t len)
{
	Slot *s = slot_of(d);

	if (!s || s->pdrv < 0 || idx < 0 || idx >= t->nsect) {
		return FM_E_NOTRACK;
	}
	if (fdr_protected(s->pdrv)) {
		return FM_E_PROTECT;
	}
	if (len > sizeof(s->wbuf)) {
		len = sizeof(s->wbuf);
	}
	memcpy(s->wbuf, src, len);
	s->wlen = len;
	s->widx = idx;
	s->wcyl = t->cyl;
	s->whead = t->head;
	return FM_OK;
}

static int ph_set_marks(fm_disk_t *d, const fm_track_t *t, int idx, int deleted)
{
	Slot *s = slot_of(d);
	int r;

	if (!s || s->pdrv < 0) {
		return FM_E_NOTRACK;
	}
	if (!s->wlen || s->widx != idx || s->wcyl != t->cyl || s->whead != t->head) {
		return FM_OK;				/* marks without data: nothing to write */
	}
	r = fdr_write_sector(s->pdrv, t->cyl, t->head, idx, s->wbuf, s->wlen, deleted);
	s->wlen = 0;
	if (r == FDR_PROTECT) {
		return FM_E_PROTECT;
	}
	if (r != FDR_OK) {
		return FM_E_IO;
	}
	if (t == &d->cur) {
		d->cur.sec[idx].data_crc_ok = 1;
		d->cur.sec[idx].deleted = (uint8_t)(deleted ? 1 : 0);
		d->cur.sec[idx].no_data = 0;
	}
	return FM_OK;
}

static int ph_format(fm_disk_t *d, int cyl, int head, const fm_cfg_t *cfg, const fm_format_t *f)
{
	static fx_fmt_sector_t fs[FM_MAX_SECTORS];
	Slot *s = slot_of(d);
	int i, n, r;

	if (!s || s->pdrv < 0) {
		return FM_E_IO;
	}
	n = f->nsect > FM_MAX_SECTORS ? FM_MAX_SECTORS : f->nsect;
	for (i = 0; i < n; i++) {
		memset(&fs[i], 0, sizeof(fs[i]));
		fs[i].c = f->sec[i].c;
		fs[i].h = f->sec[i].h;
		fs[i].r = f->sec[i].r;
		fs[i].n = f->sec[i].n;
		fs[i].fill = f->sec[i].fill;
		fs[i].len = f->sec[i].data_len;
	}
	r = fdr_format(s->pdrv, cyl, head, rot_of(cfg), cfg->media == FM_MEDIA_2DD, n ? f->sec[0].fm : 0, fs, n, 0);
	return (r == FDR_PROTECT) ? FM_E_PROTECT : (r == FDR_OK) ? FM_OK : FM_E_IO;
}

static int ph_read_diag(fm_disk_t *d, int cyl, int head, int ncode, uint8_t *out, size_t cap, int *crc_bad)
{
	Slot *s = slot_of(d);

	*crc_bad = 0;
	return (s && s->pdrv >= 0) ? fdr_diag(s->pdrv, cyl, head, ncode, out, cap, crc_bad) : -1;
}

static const fm_io_t s_io = { NULL, NULL, NULL, NULL, NULL, NULL };

static const fm_backend_t s_ops = {
	"DRIVE", ph_close, ph_flush, ph_compat, NULL,
	ph_load_track, NULL, ph_read_data, ph_write_data, ph_format, ph_geometry,
	ph_set_marks, ph_read_diag
};

/* ---- the machine's side ---- */

static void forget_slot(int drv)
{
	Slot *s = &s_slot[drv];

	if (s->disk) {
		fm_disk_free(s->disk);
		s->disk = NULL;
	}
	s->pdrv = -1;
	s->cfg_set = 0;
	s->wlen = 0;
	s->nodisk = 0;
	s->door_frames = 0;
	s->ahead = 0;
	s->ready = -1;
}

static void on_eject(int drv)
{
	if (drv >= 0 && drv < PH_DRIVES) {
		forget_slot(drv);
		if (fdd_phys_is((const char *)g_settings.fdd_image[drv])) {
			g_settings.fdd_image[drv][0] = '\0';
		}
	}
}

int fdd_phys_init(int simulated)
{
	if (s_init) {
		return fdr_board();
	}
	s_init = 1;
	return fdr_start(simulated ? &fdd_hw_sim : &fdd_hw_pi);
}

void fdd_phys_wait_probe(void)
{
	if (fdr_board()) {
		while (!fdr_probed()) {
			pal_sleep_us(10000);
		}
	}
}

int fdd_phys_count(void)
{
	return fdr_board() ? fdr_count() : 0;
}

int fdd_phys_is(const char *name)
{
	const size_t n = strlen(FDD_PHYS_MARK);

	if (name && !strncmp(name, FDD_PHYS_MARK, n) && (name[n] == '1' || name[n] == '2') && !name[n + 1]) {
		return name[n] - '0';
	}
	return 0;
}

int fdd_phys_in_use(int pdrv)
{
	int i;

	for (i = 0; i < PH_DRIVES; i++) {
		if (s_slot[i].pdrv >= 0 && s_slot[i].pdrv + 1 == pdrv) {
			return i;
		}
	}
	return -1;
}

int fdd_phys_mount(int drv, int pdrv)
{
	Slot *s;
	char name[24];

	if (drv < 0 || drv >= PH_DRIVES || pdrv < 1 || pdrv > fdd_phys_count() || fdd_phys_in_use(pdrv) >= 0) {
		return 0;
	}
	drv_fd_eject(drv);
	s = &s_slot[drv];
	forget_slot(drv);
	s->disk = fm_disk_alloc(&s_ops, &s_io, "drive");
	if (!s->disk) {
		return 0;
	}
	s->disk->priv = (void *)(intptr_t)drv;
	s->pdrv = pdrv - 1;
	s->changes = fdr_changes(s->pdrv);
	s->disk->protect = fdr_protected(s->pdrv);
	drv_fd_set_external(drv, s->disk, on_eject);
	snprintf(name, sizeof(name), "%s%d", FDD_PHYS_MARK, pdrv);
	pcs_copy((char *)g_settings.fdd_image[drv], name, NELEMENTS(g_settings.fdd_image[drv]));
	if (s_running) {
		door_open(s, drv, DOOR_FRAMES);
	}
	pal_log("fdd: real drive %d in FDD%d\n", pdrv, drv + 1);
	return 1;
}

void fdd_phys_started(void)
{
	s_running = 1;
}

static uint64_t mono_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

int fdd_phys_stalled(void)
{
	static uint64_t since;
	uint64_t held;

	if (!fdc_waiting || !fdr_board()) {
		since = 0;
		return 0;
	}
	if (!since) {
		since = mono_us();
	}
	held = mono_us() - since;
	return held > STALL_AFTER_US && held < STALL_MAX_US;
}

void fdd_phys_tick(void)
{
	int i;

	if (!fdr_board()) {
		return;
	}
	if (fdr_poll() && fdc_waiting) {
		fdc_resume();
	}
	{
		const int k = fdc_motor_running();

		/* track 0 read ahead once the machine runs the motors: the first read of a disk also times the drive
		 * (seconds), and the BIOS that waited that long for its first READ ID took the disk for single density */
		for (i = 0; k && i < PH_DRIVES; i++) {
			Slot *s = &s_slot[i];

			if (s->pdrv >= 0 && s->disk && s->ahead != fdr_changes(s->pdrv) + 1u) {
				const fm_cfg_t cfg = s->cfg_set ? s->cfg : s_default_cfg;

				s->ahead = fdr_changes(s->pdrv) + 1u;
				fdr_track(s->pdrv, 0, 0, rot_of(&cfg), &s_ahead_info);
				fdr_track(s->pdrv, 0, 1, rot_of(&cfg), &s_ahead_info);
			}
		}
	}
	/* the drives' motors follow the machine's motor line (94h bit 3), as a PC-9801's do */
	{
		int any = 0;

		for (i = 0; i < PH_DRIVES; i++) {
			any |= s_slot[i].pdrv >= 0 && s_slot[i].disk != NULL;
		}
		fdr_set_motor(any && fdc_motor_running());
	}
	for (i = 0; i < PH_DRIVES; i++) {
		Slot *s = &s_slot[i];
		uint32_t ch;
		int r;

		if (s->pdrv < 0 || !s->disk) {
			continue;
		}
		ch = fdr_changes(s->pdrv);
		r = fdr_ready(s->pdrv);
		if (r >= 0) {
			/* The drive's own READY, as the machine's controller sees a real drive's: no disk (taken out) is
			 * "not ready", one put in is ready again, and the controller polls the change into an interrupt */
			if (ch != s->changes) {
				s->changes = ch;
				s->disk->cur_valid = 0;
			}
			s->nodisk = 0;
			s->door_frames = 0;
			if (r != s->ready) {
				s->ready = r;
				s->disk->cur_valid = 0;
				drv_fd_door(i, !r);
				fdc_drive_changed(i, r);
			}
			continue;
		}
		/* motor stopped: READY tells nothing, a disk changed now is seen when it turns again */
		if (s->nodisk == 1) {
			s->nodisk = 2;
			door_open(s, i, DOOR_FRAMES);
		}
		if (ch != s->changes) {			/* another disk: the machine sees the door open and close */
			s->changes = ch;
			s->disk->cur_valid = 0;
			s->nodisk = 0;
			door_open(s, i, DOOR_FRAMES);
		}
		if (s->door_frames > 0 && --s->door_frames == 0) {
			if (s->nodisk && fdr_disk_in(s->pdrv) == 0) {
				s->door_frames = DOOR_FRAMES;	/* still no disk: stays open (pin 34 tells when one comes) */
			}
			else {
				s->nodisk = 0;
				drv_fd_door(i, 0);
				fdc_drive_changed(i, 1);
			}
		}
	}
}

/* Nothing: a disk changed while the window was open is seen by READY, as on a PC-9801 (the cache was dropped here
 * before READY was read with the motor turning, and the door it showed open broke a FORMAT) */
void fdd_phys_menu_opened(void)
{
}

int fdd_phys_busy(void)
{
	return fdr_board() && fdr_busy();
}

void fdd_phys_stop(void)
{
	fdr_stop();
}
