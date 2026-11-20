/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * hostfile_posix.c - the files the machine reads and writes (core/include/hostfile.h): the SD card's folder, plus
 * the ROMs built into the program under ":builtin/...". */
#include <compiler.h>
#include <hostfile.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include "pal.h"

/* What the machine writes goes to the card from a thread of its own, half a second after the last write. The card is
 * mounted with "flush" and waits on it cost the machine's thread tens of milliseconds a sector: the music played
 * while a game wrote its user disk broke up. */
#define SYNC_DELAY_US	500000

static pthread_mutex_t s_sync_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_sync_cv = PTHREAD_COND_INITIALIZER;
static int s_sync_started, s_sync_wanted;

static void *sync_thread(void *arg)
{
	(void)arg;
	for (;;) {
		pthread_mutex_lock(&s_sync_mx);
		while (!s_sync_wanted) {
			pthread_cond_wait(&s_sync_cv, &s_sync_mx);
		}
		s_sync_wanted = 0;
		pthread_mutex_unlock(&s_sync_mx);
		usleep(SYNC_DELAY_US);		/* the writes that follow go with these */
		pthread_mutex_lock(&s_sync_mx);
		s_sync_wanted = 0;
		pthread_mutex_unlock(&s_sync_mx);
		sync();
	}
	return NULL;
}

static void sync_soon(void)
{
	pthread_mutex_lock(&s_sync_mx);
	if (!s_sync_started) {
		pthread_t t;
		pthread_attr_t a;

		pthread_attr_init(&a);
		pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
		s_sync_started = (pthread_create(&t, &a, sync_thread, NULL) == 0) ? 1 : -1;
		pthread_attr_destroy(&a);
	}
	s_sync_wanted = 1;
	pthread_cond_signal(&s_sync_cv);
	pthread_mutex_unlock(&s_sync_mx);
}

struct HostFileTag {
	int		fd;		/* -1: a built-in ROM */
	const UINT8	*blob;
	size_t		len, pos;
	int		dirty;		/* written since the last sync */
};

extern const UINT8 pal_rom_bios_start[], pal_rom_bios_end[];
extern const UINT8 pal_rom_font_start[], pal_rom_font_end[];
extern const UINT8 pal_rom_hdd_start[], pal_rom_hdd_end[];

static char s_root[MAX_PATH] = ".";

void pal_set_root(const char *dir)
{
	size_t n;

	snprintf(s_root, sizeof(s_root), "%s", (dir && dir[0]) ? dir : ".");
	n = strlen(s_root);
	while (n > 1 && s_root[n - 1] == '/') {
		s_root[--n] = '\0';
	}
}

const char *pal_root(void)
{
	return s_root;
}

static const UINT8 *builtin(const char *path, size_t *len)
{
	if (!strcmp(path, ":builtin/BIOS.ROM")) {
		*len = (size_t)(pal_rom_bios_end - pal_rom_bios_start);
		return pal_rom_bios_start;
	}
	if (!strcmp(path, ":builtin/FONT.ROM")) {
		*len = (size_t)(pal_rom_font_end - pal_rom_font_start);
		return pal_rom_font_start;
	}
	if (!strcmp(path, ":builtin/HDDROM.BIN")) {
		*len = (size_t)(pal_rom_hdd_end - pal_rom_hdd_start);
		return pal_rom_hdd_start;
	}
	return NULL;
}

static void full_path(char *out, size_t n, const char *path)
{
	snprintf(out, n, "%s%s%s", s_root, (path[0] == '/') ? "" : "/", path);
}

static HFILE open_with(const char *path, int flags)
{
	char full[MAX_PATH * 2];
	const UINT8 *b;
	size_t len = 0;
	HFILE h;
	int fd = -1;

	if (path == NULL || path[0] == '\0') {
		return NULL;
	}
	b = builtin(path, &len);
	if (b == NULL) {
		if (path[0] == ':') {
			return NULL;
		}
		full_path(full, sizeof(full), path);
		fd = open(full, flags | O_CLOEXEC, 0644);
		if (fd < 0) {
			return NULL;
		}
	}
	else if (flags != O_RDONLY) {
		return NULL;
	}
	h = (HFILE)calloc(1, sizeof(*h));
	if (h == NULL) {
		if (fd >= 0) {
			close(fd);
		}
		return NULL;
	}
	h->fd = fd;
	h->blob = b;
	h->len = len;
	return h;
}

void hf_init(void)
{
}

void hf_term(void)
{
}

HFILE hf_open(const char *path)
{
	return open_with(path, O_RDONLY);
}

HFILE hf_open_rw(const char *path)
{
	return open_with(path, O_RDWR);
}

HFILE hf_create(const char *path)
{
	return open_with(path, O_RDWR | O_CREAT | O_TRUNC);
}

long hf_seek(HFILE h, long pos, int whence)
{
	off_t r;

	if (h == NULL) {
		return 0;
	}
	if (h->fd < 0) {
		long p = (whence == HF_SEEK_CUR) ? (long)h->pos + pos : (whence == HF_SEEK_END) ? (long)h->len + pos : pos;

		if (p < 0) {
			p = 0;
		}
		if (p > (long)h->len) {
			p = (long)h->len;
		}
		h->pos = (size_t)p;
		return p;
	}
	r = lseek(h->fd, pos, (whence == HF_SEEK_CUR) ? SEEK_CUR : (whence == HF_SEEK_END) ? SEEK_END : SEEK_SET);
	return (r < 0) ? 0 : (long)r;
}

UINT hf_read(HFILE h, void *data, UINT length)
{
	UINT done = 0;

	if (h == NULL) {
		return 0;
	}
	if (h->fd < 0) {
		size_t n = h->len - h->pos;

		if (n > length) {
			n = length;
		}
		memcpy(data, h->blob + h->pos, n);
		h->pos += n;
		return (UINT)n;
	}
	while (done < length) {
		ssize_t n = read(h->fd, (char *)data + done, length - done);

		if (n <= 0) {
			break;
		}
		done += (UINT)n;
	}
	return done;
}

UINT hf_write(HFILE h, const void *data, UINT length)
{
	UINT done = 0;

	if (h == NULL || h->fd < 0) {
		return 0;
	}
	h->dirty = 1;
	if (length == 0) {			/* the file ends here */
		if (ftruncate(h->fd, lseek(h->fd, 0, SEEK_CUR))) {
		}
		sync_soon();
		return 0;
	}
	while (done < length) {
		ssize_t n = write(h->fd, (const char *)data + done, length - done);

		if (n <= 0) {
			break;
		}
		done += (UINT)n;
	}
	sync_soon();
	return done;
}

short hf_close(HFILE h)
{
	if (h == NULL) {
		return -1;
	}
	if (h->fd >= 0) {
		if (h->dirty) {
			fdatasync(h->fd);
		}
		close(h->fd);
	}
	free(h);
	return 0;
}

long hf_size(HFILE h)
{
	struct stat st;

	if (h == NULL) {
		return 0;
	}
	if (h->fd < 0) {
		return (long)h->len;
	}
	return fstat(h->fd, &st) ? 0 : (long)st.st_size;
}

short hf_delete(const char *path)
{
	char full[MAX_PATH * 2];

	if (path == NULL || path[0] == '\0' || path[0] == ':') {
		return -1;
	}
	full_path(full, sizeof(full), path);
	return (short)unlink(full);
}

short hf_attr(const char *path)
{
	char full[MAX_PATH * 2];
	struct stat st;
	size_t len;

	if (path == NULL || path[0] == '\0') {
		return -1;
	}
	if (builtin(path, &len)) {
		return HF_ATTR_FILE | HF_ATTR_RO;
	}
	full_path(full, sizeof(full), path);
	if (stat(full, &st)) {
		return -1;
	}
	if (S_ISDIR(st.st_mode)) {
		return HF_ATTR_DIR;
	}
	return (short)(HF_ATTR_FILE | (access(full, W_OK) ? HF_ATTR_RO : 0));
}
