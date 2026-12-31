/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * fdd_image.c - an HDM image (1.2 MB 2HD: 77 cylinders x 2 sides x 8 sectors of 1024 bytes) of the disk in a real
 * drive. Track by track: each is read (and not kept in the drives' cache), its eight sectors go into the file, and it
 * is let go. Nothing of the disk is kept beyond the track being written, and nothing goes anywhere but the file. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <hostfile.h>
#include "fdd_drive.h"
#include "fdd_image.h"

#define HDM_CYLS	77
#define HDM_SECTS	8
#define HDM_SIZE	1024
#define HDM_TRIES	3			/* a track with a sector not read is read again from the disk */
#define DATA_CAP	((size_t)FX_MAX_SECT * FX_SECT_MAX_LEN)

static pthread_mutex_t s_lk = PTHREAD_MUTEX_INITIALIZER;
static pthread_t s_thread;
static int s_up, s_drv;
static volatile int s_cancel;
static char s_path[256];
static fdd_image_t s_st;

static void set_state(int state)
{
	pthread_mutex_lock(&s_lk);
	s_st.state = state;
	pthread_mutex_unlock(&s_lk);
}

/* the 1024-byte sectors 1..8 of a track into buf, over what earlier reads of it left there (have[]: 0 none, 1 a bad
 * CRC, 2 good); how many are good, -1 if the disk is not one an HDM holds (recorded at another rate) */
static int take_track(const fdr_trackinfo_t *ti, const uint8_t *data, uint8_t *buf, int *have)
{
	uint32_t best = 0;
	int k, good = 0;

	for (k = 0; k < ti->nsec; k++) {
		const fx_sector_t *s = &ti->sec[k];

		if (!s->fm && s->data_ns && s->len) {
			const uint32_t c = (uint32_t)((uint64_t)s->data_ns / ((uint64_t)s->len * 16u));

			if (!best || c < best) {
				best = c;
			}
		}
		if (s->n == 3 && s->r >= 1 && s->r <= HDM_SECTS && s->len == HDM_SIZE && !s->no_data && !s->fm &&
		    s->off + HDM_SIZE <= DATA_CAP) {
			const int i = s->r - 1, ok = s->data_ok ? 2 : 1;

			if (ok > have[i]) {		/* a good copy over a bad one */
				memcpy(buf + (size_t)i * HDM_SIZE, data + s->off, HDM_SIZE);
				have[i] = ok;
			}
		}
	}
	if (!best) {
		best = ti->cell_ns;
	}
	if (ti->nsec && best && (best * 100 < 1000u * 92 || best * 100 > 1000u * 108)) {
		return -1;				/* not 500 kbit/s at 360 rpm: not a 1.2 MB disk */
	}
	for (k = 0; k < HDM_SECTS; k++) {
		good += have[k] == 2;
	}
	return good;
}

static void *image_thread(void *arg)
{
	static uint8_t buf[HDM_SECTS * HDM_SIZE];
	static fdr_trackinfo_t ti;
	uint8_t *data = (uint8_t *)malloc(DATA_CAP);
	HFILE f = NULL;
	int t, state = data ? FDI_DONE : FDI_ERROR;

	(void)arg;
	fdr_wait_idle();				/* the machine's writes on the disk first */
	for (t = 0; t < HDM_CYLS * 2 && state == FDI_DONE; t++) {
		int tries, good = 0, seen = 0, have[HDM_SECTS] = { 0 }, k;

		if (s_cancel) {
			state = FDI_CANCELED;
			break;
		}
		memset(buf, 0, sizeof(buf));
		for (tries = 0; tries < HDM_TRIES && good < HDM_SECTS; tries++) {
			int r;

			if (tries && s_cancel) {
				break;
			}
			r = fdr_sync_read(s_drv, t >> 1, t & 1, FDR_RPM360, FDR_READ_NOKEEP | (tries ? FDR_READ_FRESH : 0), &ti, data,
					  DATA_CAP, NULL, 0, NULL);
			if (r == FDR_NODISK || r == FDR_NODRIVE) {
				state = FDI_NODISK;
			}
			else if (r == FDR_OK) {
				good = take_track(&ti, data, buf, have);
				if (good < 0) {
					state = FDI_NOT_HDM;
				}
			}
			else if (r != FDR_ERROR) {
				state = FDI_ERROR;
			}
			if (state != FDI_DONE) {
				break;
			}
		}
		if (state != FDI_DONE) {
			break;
		}
		for (k = 0; k < HDM_SECTS; k++) {
			seen += have[k] != 0;
		}
		if (t == 0 && seen < HDM_SECTS) {
			state = FDI_NOT_HDM;		/* the first track is eight 1024-byte sectors on a disk an HDM holds */
			break;
		}
		if (!f) {				/* the file is made once the disk is known to be one */
			f = hf_create(s_path);
			if (!f) {
				state = FDI_NOFILE;
				break;
			}
		}
		if (hf_write(f, buf, sizeof(buf)) != sizeof(buf)) {
			state = FDI_WRITE;
			break;
		}
		pthread_mutex_lock(&s_lk);
		s_st.cyl = t / 2 + 1;
		s_st.bad += HDM_SECTS - (good > 0 ? good : 0);
		pthread_mutex_unlock(&s_lk);
	}
	if (f) {
		hf_close(f);
		if (state != FDI_DONE) {
			hf_delete(s_path);		/* no half image is left */
		}
	}
	memset(buf, 0, sizeof(buf));
	free(data);
	set_state(state);
	return NULL;
}

int fdd_image_start(int pdrv, const char *path)
{
	if (s_up || pdrv < 1 || pdrv > fdr_count()) {
		return 0;
	}
	memset(&s_st, 0, sizeof(s_st));
	s_st.state = FDI_RUN;
	s_st.cyls = HDM_CYLS;
	s_cancel = 0;
	s_drv = pdrv - 1;
	snprintf(s_path, sizeof(s_path), "%s", path);
	if (pthread_create(&s_thread, NULL, image_thread, NULL)) {
		return 0;
	}
	s_up = 1;
	return 1;
}

void fdd_image_poll(fdd_image_t *st)
{
	pthread_mutex_lock(&s_lk);
	*st = s_st;
	pthread_mutex_unlock(&s_lk);
}

void fdd_image_cancel(void)
{
	s_cancel = 1;
}

void fdd_image_end(void)
{
	if (s_up) {
		s_cancel = 1;
		pthread_join(s_thread, NULL);
		s_up = 0;
	}
}
