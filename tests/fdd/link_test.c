/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * link_test.c - the FDD Link requests (win/fddlink/98pi_fdd.h) through fdd_link_serve() on a socket pair, the drives
 * simulated (drive 1 with a disk, drive 2 empty): INFO, READ_TRACK (with the raw capture), WRITE_SECTOR (then found on the simulated disk), FORMAT_TRACK,
 * a bad request, END. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include "fdd_drive.h"
#include "fdd_link.h"
#include "98pi_fdd.h"

static int s_fail;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); s_fail++; } } while (0)

static int s_sock[2];
static int s_end_result = -1;
static uint8_t s_ans[3u * 1024 * 1024];

static void *server(void *arg)
{
	(void)arg;
	s_end_result = fdd_link_serve(s_sock[1], NULL);
	return NULL;
}

static int full(int fd, void *b, size_t n, int w)
{
	uint8_t *p = b;

	while (n) {
		const ssize_t k = w ? write(fd, p, n) : read(fd, p, n);

		if (k <= 0) return -1;
		p += k;
		n -= (size_t)k;
	}
	return 0;
}

static uint32_t s_seq;

/* one request; the answer's payload in s_ans, its status returned (-1 broken) */
static int request(uint8_t cmd, const void *a, size_t alen, const void *b, size_t blen, uint32_t *len)
{
	p98_hdr_t h = { { P98_MAGIC0, P98_MAGIC1 }, cmd, 0, ++s_seq, (uint32_t)(alen + blen) };

	if (full(s_sock[0], &h, sizeof(h), 1) || (alen && full(s_sock[0], (void *)a, alen, 1)) || (blen && full(s_sock[0], (void *)b, blen, 1))) {
		return -1;
	}
	if (full(s_sock[0], &h, sizeof(h), 0) || h.seq != s_seq || h.cmd != cmd || h.len > sizeof(s_ans)) {
		return -1;
	}
	if (h.len && full(s_sock[0], s_ans, h.len, 0)) {
		return -1;
	}
	*len = h.len;
	return h.status;
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char img[512], saved[512];
	pthread_t th;
	uint32_t len;
	int st, i;

	snprintf(img, sizeof(img), "%s/link_a.hdm", dir);
	{
		FILE *f = fopen(img, "wb");

		for (i = 0; i < 1261568; i++) fputc((uint8_t)(i * 5 + (i >> 10)), f);
		fclose(f);
	}
	fdd_hw_sim_insert(0, img, 0);
	CHECK(fdr_start(&fdd_hw_sim), "start");
	fdr_wait_idle();
	socketpair(AF_UNIX, SOCK_STREAM, 0, s_sock);
	pthread_create(&th, NULL, server, NULL);

	st = request(P98_INFO, NULL, 0, NULL, 0, &len);
	{
		p98_info_t inf;

		memcpy(&inf, s_ans, sizeof(inf));
		CHECK(st == P98_OK && len == sizeof(inf) && inf.version == P98_VERSION && inf.ndrives == 2, "INFO: st %d len %u drives %d", st, len,
		      inf.ndrives);
		CHECK(inf.drive[0].line == 0 && inf.drive[1].line == 1, "INFO: lines %d %d", inf.drive[0].line, inf.drive[1].line);
	}

	{
		p98_read_req_t q = { 0, 3, 1, P98_RPM360, P98_READ_FRESH | P98_READ_RAW, { 0 } };
		p98_track_t t;
		const p98_sector_t *s;
		const uint8_t *data;
		int k, bad = 0;

		st = request(P98_READ_TRACK, &q, sizeof(q), NULL, 0, &len);
		memcpy(&t, s_ans, sizeof(t));
		CHECK(st == P98_OK && t.nsec == 8, "READ: st %d nsec %d", st, t.nsec);
		CHECK(t.raw_len > 150000 && t.raw_hz == 8000000, "READ: raw %u at %u", t.raw_len, t.raw_hz);
		CHECK(len == sizeof(t) + t.nsec * sizeof(p98_sector_t) + t.nsec * 1024u + t.raw_len, "READ: length %u", len);
		s = (const p98_sector_t *)(s_ans + sizeof(t));
		data = s_ans + sizeof(t) + t.nsec * sizeof(p98_sector_t);
		for (k = 0; k < t.nsec; k++) {
			const size_t at = ((size_t)(3 * 2 + 1) * 8 + (size_t)(s[k].r - 1)) * 1024;
			int j;

			for (j = 0; j < 1024; j++) {
				if (data[k * 1024 + j] != (uint8_t)((at + j) * 5 + ((at + j) >> 10))) break;
			}
			bad += j < 1024 || !(s[k].flags & P98_S_DATA_OK);
		}
		CHECK(bad == 0, "READ: %d sectors wrong", bad);
	}

	{
		p98_write_req_t w = { 0, 7, 0, P98_RPM360, 7, 0, 6, 3, 0, { 0 }, 1024 };
		uint8_t d[1024];
		FILE *f;
		uint8_t back[1024];

		for (i = 0; i < 1024; i++) d[i] = (uint8_t)(255 - i);
		st = request(P98_WRITE_SECTOR, &w, sizeof(w), d, sizeof(d), &len);
		CHECK(st == P98_OK, "WRITE: st %d", st);
		snprintf(saved, sizeof(saved), "%s/link_saved.hdm", dir);
		fdd_hw_sim_save(0, saved);
		f = fopen(saved, "rb");
		fseek(f, (long)(((7 * 2 + 0) * 8 + 5) * 1024), SEEK_SET);
		CHECK(fread(back, 1, 1024, f) == 1024 && !memcmp(back, d, 1024), "WRITE: not on the disk");
		fclose(f);
		w.r = 99;
		st = request(P98_WRITE_SECTOR, &w, sizeof(w), d, sizeof(d), &len);
		CHECK(st == P98_E_IO, "WRITE to a missing sector: st %d", st);
	}

	{
		p98_format_req_t q = { 0, 12, 1, P98_RPM360, 0, 0, 8, 0, 0xe5, { 0 } };
		p98_chrn_t c[8];
		p98_read_req_t r = { 0, 12, 1, P98_RPM360, P98_READ_FRESH, { 0 } };
		p98_track_t t;

		for (i = 0; i < 8; i++) {
			c[i].c = 12;
			c[i].h = 1;
			c[i].r = (uint8_t)(i + 1);
			c[i].n = 3;
		}
		st = request(P98_FORMAT_TRACK, &q, sizeof(q), c, sizeof(c), &len);
		CHECK(st == P98_OK, "FORMAT: st %d", st);
		st = request(P98_READ_TRACK, &r, sizeof(r), NULL, 0, &len);
		memcpy(&t, s_ans, sizeof(t));
		CHECK(st == P98_OK && t.nsec == 8 && s_ans[sizeof(t) + 8 * sizeof(p98_sector_t)] == 0xe5, "FORMAT: read back %d sectors", t.nsec);
	}

	st = request(0x7f, NULL, 0, NULL, 0, &len);
	CHECK(st == P98_E_BADREQ, "bad request: st %d", st);
	{
		p98_read_req_t q = { 1, 0, 0, 0, 0, { 0 } };

		st = request(P98_READ_TRACK, &q, sizeof(q), NULL, 0, &len);
		CHECK(st == P98_E_NODISK, "the second drive, empty: st %d", st);
		q.drive = 5;
		st = request(P98_READ_TRACK, &q, sizeof(q), NULL, 0, &len);
		CHECK(st == P98_E_NODRIVE, "no such drive: st %d", st);
	}
	st = request(P98_END, NULL, 0, NULL, 0, &len);
	CHECK(st == P98_OK, "END: st %d", st);
	pthread_join(th, NULL);
	CHECK(s_end_result == 1, "serve did not end with END");
	fdr_stop();
	printf(s_fail ? "link_test: %d FAILED\n" : "link_test: all passed\n", s_fail);
	return s_fail ? 1 : 0;
}
