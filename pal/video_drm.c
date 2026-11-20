/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * video_drm.c - the picture, through DRM/KMS to HDMI.
 *
 * The machine draws into one standing 640x480 RGB565 picture (host_frame; only the rows that changed are redrawn, so
 * this picture is never swapped). The present thread copies it into the back one of two scan-out buffers and flips
 * at the vertical blank; the display controller's scaler (a plane of the HVS) enlarges it to the screen, so the
 * enlargement costs the CPU nothing. The composite of a frame (core/video/compose.c) runs on this thread too. */
#include <compiler.h>
#include <host.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include "pal.h"

#define SRC_W	640
#define SRC_H	480

typedef struct {
	uint32_t	handle, fb_id;
	UINT16		*map;
	size_t		size;
	uint32_t	pitch;
} ScanBuf;

typedef struct {
	uint32_t	fb_id, crtc_id, src_x, src_y, src_w, src_h, crtc_x, crtc_y, crtc_w, crtc_h, filter;
} PlaneProps;

static int s_fd = -1;
static uint32_t s_conn, s_crtc, s_plane, s_mode_blob;
static uint32_t s_p_conn_crtc, s_p_crtc_mode, s_p_crtc_active;
static PlaneProps s_pp;
static uint64_t s_filter_nearest;
static int s_has_filter;
static drmModeModeInfo s_mode;
static ScanBuf s_buf[2];
static int s_back;				/* the buffer not on the screen */
static UINT16 *s_frame;				/* the standing picture */

static pthread_t s_thread;
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cv = PTHREAD_COND_INITIALIZER, s_cv_done = PTHREAD_COND_INITIALIZER;
static void (*s_job_fn)(const void *);
static const void *s_job_arg;
static int s_job_lines;				/* > 0: a picture of that many lines is waiting to be shown */
static int s_job_posted;			/* a composite was handed over since pal_video_take_job() */
static volatile int s_busy, s_quit;
static int s_scale_mode, s_shown_lines, s_shown_mode = -1;
static volatile int s_flip_pending;

/* ---- */
static uint32_t prop_id(uint32_t obj, uint32_t type, const char *name, uint64_t *enum_value, const char *enum_name)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(s_fd, obj, type);
	uint32_t id = 0, i;
	int e;

	if (props == NULL) {
		return 0;
	}
	for (i = 0; i < props->count_props && !id; i++) {
		drmModePropertyRes *p = drmModeGetProperty(s_fd, props->props[i]);

		if (p == NULL) {
			continue;
		}
		if (!strcmp(p->name, name)) {
			id = p->prop_id;
			if (enum_value) {
				id = 0;
				for (e = 0; e < p->count_enums; e++) {
					if (!strcmp(p->enums[e].name, enum_name)) {
						*enum_value = p->enums[e].value;
						id = p->prop_id;
					}
				}
			}
		}
		drmModeFreeProperty(p);
	}
	drmModeFreeObjectProperties(props);
	return id;
}

static int make_buf(ScanBuf *b)
{
	struct drm_mode_create_dumb cd;
	struct drm_mode_map_dumb md;
	uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };

	memset(&cd, 0, sizeof(cd));
	cd.width = SRC_W;
	cd.height = SRC_H;
	cd.bpp = 16;
	if (drmIoctl(s_fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd)) {
		return -1;
	}
	b->handle = cd.handle;
	b->pitch = cd.pitch;
	b->size = (size_t)cd.size;
	handles[0] = cd.handle;
	pitches[0] = cd.pitch;
	if (drmModeAddFB2(s_fd, SRC_W, SRC_H, DRM_FORMAT_RGB565, handles, pitches, offsets, &b->fb_id, 0)) {
		return -1;
	}
	memset(&md, 0, sizeof(md));
	md.handle = cd.handle;
	if (drmIoctl(s_fd, DRM_IOCTL_MODE_MAP_DUMB, &md)) {
		return -1;
	}
	b->map = (UINT16 *)mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, s_fd, (off_t)md.offset);
	if (b->map == MAP_FAILED) {
		b->map = NULL;
		return -1;
	}
	memset(b->map, 0, b->size);
	return 0;
}

static int plane_has_format(const drmModePlane *p, uint32_t fmt)
{
	uint32_t i;

	for (i = 0; i < p->count_formats; i++) {
		if (p->formats[i] == fmt) {
			return 1;
		}
	}
	return 0;
}

/* the first connected output, its preferred mode, a CRTC for it and that CRTC's primary plane */
static int find_output(void)
{
	drmModeRes *res = drmModeGetResources(s_fd);
	drmModePlaneRes *pres;
	int i, j, crtc_index = -1;
	uint32_t k;

	if (res == NULL) {
		return -1;
	}
	for (i = 0; i < res->count_connectors && !s_conn; i++) {
		drmModeConnector *c = drmModeGetConnector(s_fd, res->connectors[i]);

		if (c == NULL) {
			continue;
		}
		if (c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
			const drmModeModeInfo *m = &c->modes[0];

			for (j = 0; j < c->count_modes; j++) {
				if (c->modes[j].type & DRM_MODE_TYPE_PREFERRED) {
					m = &c->modes[j];
					break;
				}
			}
			s_mode = *m;
			for (j = 0; j < c->count_encoders && crtc_index < 0; j++) {
				drmModeEncoder *e = drmModeGetEncoder(s_fd, c->encoders[j]);
				int n;

				if (e == NULL) {
					continue;
				}
				for (n = 0; n < res->count_crtcs; n++) {
					if (e->possible_crtcs & (1u << n)) {
						crtc_index = n;
						break;
					}
				}
				drmModeFreeEncoder(e);
			}
			if (crtc_index >= 0) {
				s_conn = c->connector_id;
				s_crtc = res->crtcs[crtc_index];
			}
		}
		drmModeFreeConnector(c);
	}
	drmModeFreeResources(res);
	if (!s_conn) {
		return -1;
	}
	pres = drmModeGetPlaneResources(s_fd);
	if (pres == NULL) {
		return -1;
	}
	for (k = 0; k < pres->count_planes && !s_plane; k++) {
		drmModePlane *p = drmModeGetPlane(s_fd, pres->planes[k]);
		uint64_t primary = 0;

		if (p == NULL) {
			continue;
		}
		if ((p->possible_crtcs & (1u << crtc_index)) && plane_has_format(p, DRM_FORMAT_RGB565) &&
		    prop_id(p->plane_id, DRM_MODE_OBJECT_PLANE, "type", &primary, "Primary")) {
			drmModeObjectProperties *props = drmModeObjectGetProperties(s_fd, p->plane_id, DRM_MODE_OBJECT_PLANE);
			uint32_t tid = prop_id(p->plane_id, DRM_MODE_OBJECT_PLANE, "type", NULL, NULL), n;

			for (n = 0; props && n < props->count_props; n++) {
				if (props->props[n] == tid && props->prop_values[n] == primary) {
					s_plane = p->plane_id;
				}
			}
			if (props) {
				drmModeFreeObjectProperties(props);
			}
		}
		drmModeFreePlane(p);
	}
	drmModeFreePlaneResources(pres);
	return s_plane ? 0 : -1;
}

/* where the picture goes on the screen: mode 0 the largest that fits with square dots, mode 1 the largest whole multiple */
static void dest_rect(int lines, int mode, int *x, int *y, int *w, int *h)
{
	const int sw = s_mode.hdisplay, sh = s_mode.vdisplay;

	if (mode == 1 && sw >= SRC_W && sh >= lines) {
		const int n = MIN(sw / SRC_W, sh / lines);

		*w = SRC_W * n;
		*h = lines * n;
	}
	else if ((long)sw * lines <= (long)sh * SRC_W) {
		*w = sw;
		*h = (int)((long)sw * lines / SRC_W);
	}
	else {
		*h = sh;
		*w = (int)((long)sh * SRC_W / lines);
	}
	*x = (sw - *w) / 2;
	*y = (sh - *h) / 2;
}

static void add_plane(drmModeAtomicReq *req, uint32_t fb, int lines, int mode)
{
	int x, y, w, h;

	dest_rect(lines, mode, &x, &y, &w, &h);
	drmModeAtomicAddProperty(req, s_plane, s_pp.fb_id, fb);
	drmModeAtomicAddProperty(req, s_plane, s_pp.crtc_id, s_crtc);
	drmModeAtomicAddProperty(req, s_plane, s_pp.src_x, 0);
	drmModeAtomicAddProperty(req, s_plane, s_pp.src_y, 0);
	drmModeAtomicAddProperty(req, s_plane, s_pp.src_w, (uint64_t)SRC_W << 16);
	drmModeAtomicAddProperty(req, s_plane, s_pp.src_h, (uint64_t)lines << 16);
	drmModeAtomicAddProperty(req, s_plane, s_pp.crtc_x, (uint64_t)x);
	drmModeAtomicAddProperty(req, s_plane, s_pp.crtc_y, (uint64_t)y);
	drmModeAtomicAddProperty(req, s_plane, s_pp.crtc_w, (uint64_t)w);
	drmModeAtomicAddProperty(req, s_plane, s_pp.crtc_h, (uint64_t)h);
	if (s_has_filter && mode == 1) {
		drmModeAtomicAddProperty(req, s_plane, s_pp.filter, s_filter_nearest);
	}
}

static void on_flip(int fd, unsigned seq, unsigned sec, unsigned usec, void *data)
{
	(void)fd; (void)seq; (void)sec; (void)usec; (void)data;
	s_flip_pending = 0;
}

static void wait_flip(void)
{
	drmEventContext ev;
	struct pollfd pfd;

	memset(&ev, 0, sizeof(ev));
	ev.version = 2;
	ev.page_flip_handler = on_flip;
	while (s_flip_pending && !s_quit) {
		pfd.fd = s_fd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, 100) > 0) {
			drmHandleEvent(s_fd, &ev);
		}
		else {
			break;			/* no flip came (the screen went away): do not hang on it */
		}
	}
	s_flip_pending = 0;
}

/* copy the standing picture into the back buffer and flip to it at the next vertical blank */
static void show(int lines)
{
	ScanBuf *b = &s_buf[s_back];
	drmModeAtomicReq *req;
	const int mode = s_scale_mode;
	int y, flags = DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK;

	if (lines < 200) {
		lines = 400;
	}
	if (lines > SRC_H) {
		lines = SRC_H;
	}
	if (b->pitch == SRC_W * 2) {
		memcpy(b->map, s_frame, (size_t)SRC_W * 2 * (size_t)lines);
	}
	else {
		for (y = 0; y < lines; y++) {
			memcpy((UINT8 *)b->map + (size_t)y * b->pitch, s_frame + (size_t)y * SRC_W, SRC_W * 2);
		}
	}
	req = drmModeAtomicAlloc();
	if (req == NULL) {
		return;
	}
	if (lines != s_shown_lines || mode != s_shown_mode) {
		add_plane(req, b->fb_id, lines, mode);
	}
	else {
		drmModeAtomicAddProperty(req, s_plane, s_pp.fb_id, b->fb_id);
	}
	s_flip_pending = 1;
	if (drmModeAtomicCommit(s_fd, req, (uint32_t)flags, NULL) == 0) {
		s_shown_lines = lines;
		s_shown_mode = mode;
		s_back ^= 1;
		wait_flip();
	}
	else {
		s_flip_pending = 0;
	}
	drmModeAtomicFree(req);
}

static void *present_thread(void *arg)
{
	(void)arg;
	for (;;) {
		void (*fn)(const void *);
		const void *fa;
		int lines;

		pthread_mutex_lock(&s_mx);
		while (!s_quit && !s_job_fn && !s_job_lines) {
			pthread_cond_wait(&s_cv, &s_mx);
		}
		if (s_quit) {
			pthread_mutex_unlock(&s_mx);
			break;
		}
		fn = s_job_fn;
		fa = s_job_arg;
		lines = s_job_lines;
		pthread_mutex_unlock(&s_mx);

		if (fn) {
			fn(fa);
		}
		if (lines && s_fd >= 0) {
			show(lines);
		}
		pthread_mutex_lock(&s_mx);
		s_job_fn = NULL;
		s_job_lines = 0;
		s_busy = 0;
		pthread_cond_broadcast(&s_cv_done);
		pthread_mutex_unlock(&s_mx);
	}
	return NULL;
}

/* ---- */
UINT16 *host_frame(int *width, int *height, int *stride)
{
	*width = SRC_W;
	*height = SRC_H;
	*stride = SRC_W * 2;
	return s_frame;
}

UINT16 *pal_video_frame(void)
{
	return s_frame;
}

/* 0: the picture is on HDMI. -1: no screen (the machine still runs; nothing is shown) */
int pal_video_open(int cpu)
{
	drmModeAtomicReq *req;
	char name[32];
	int i, ok = -1;

	if (s_frame == NULL) {
		if (posix_memalign((void **)&s_frame, 4096, (size_t)SRC_W * SRC_H * 2)) {
			s_frame = NULL;
			return -1;
		}
		memset(s_frame, 0, (size_t)SRC_W * SRC_H * 2);
	}
	for (i = 0; i < 4 && ok; i++) {
		snprintf(name, sizeof(name), "/dev/dri/card%d", i);
		s_fd = open(name, O_RDWR | O_CLOEXEC);
		if (s_fd < 0) {
			continue;
		}
		if (drmSetClientCap(s_fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) == 0 && drmSetClientCap(s_fd, DRM_CLIENT_CAP_ATOMIC, 1) == 0 &&
		    find_output() == 0) {
			ok = 0;
		}
		else {
			close(s_fd);
			s_fd = -1;
			s_conn = s_crtc = s_plane = 0;
		}
	}
	if (ok == 0) {
		s_p_conn_crtc = prop_id(s_conn, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", NULL, NULL);
		s_p_crtc_mode = prop_id(s_crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", NULL, NULL);
		s_p_crtc_active = prop_id(s_crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL, NULL);
		s_pp.fb_id = prop_id(s_plane, DRM_MODE_OBJECT_PLANE, "FB_ID", NULL, NULL);
		s_pp.crtc_id = prop_id(s_plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID", NULL, NULL);
		s_pp.src_x = prop_id(s_plane, DRM_MODE_OBJECT_PLANE, "SRC_X", NULL, NULL);
		s_pp.src_y = prop_id(s_plane, DRM_MODE_OBJECT_PLANE, "SRC_Y", NULL, NULL);
		s_pp.src_w = prop_id(s_plane, DRM_MODE_OBJECT_PLANE, "SRC_W", NULL, NULL);
		s_pp.src_h = prop_id(s_plane, DRM_MODE_OBJECT_PLANE, "SRC_H", NULL, NULL);
		s_pp.crtc_x = prop_id(s_plane, DRM_MODE_OBJECT_PLANE, "CRTC_X", NULL, NULL);
		s_pp.crtc_y = prop_id(s_plane, DRM_MODE_OBJECT_PLANE, "CRTC_Y", NULL, NULL);
		s_pp.crtc_w = prop_id(s_plane, DRM_MODE_OBJECT_PLANE, "CRTC_W", NULL, NULL);
		s_pp.crtc_h = prop_id(s_plane, DRM_MODE_OBJECT_PLANE, "CRTC_H", NULL, NULL);
		s_pp.filter = prop_id(s_plane, DRM_MODE_OBJECT_PLANE, "SCALING_FILTER", &s_filter_nearest, "Nearest Neighbor");
		s_has_filter = s_pp.filter != 0;
		if (make_buf(&s_buf[0]) || make_buf(&s_buf[1]) ||
		    drmModeCreatePropertyBlob(s_fd, &s_mode, sizeof(s_mode), &s_mode_blob)) {
			ok = -1;
		}
	}
	if (ok == 0) {
		req = drmModeAtomicAlloc();
		drmModeAtomicAddProperty(req, s_conn, s_p_conn_crtc, s_crtc);
		drmModeAtomicAddProperty(req, s_crtc, s_p_crtc_mode, s_mode_blob);
		drmModeAtomicAddProperty(req, s_crtc, s_p_crtc_active, 1);
		add_plane(req, s_buf[0].fb_id, 400, s_scale_mode);
		if (drmModeAtomicCommit(s_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL)) {
			pal_log("video: mode set failed (%s)\n", strerror(errno));
			ok = -1;
		}
		drmModeAtomicFree(req);
		s_shown_lines = 400;
		s_shown_mode = s_scale_mode;
		s_back = 1;
	}
	if (ok) {
		pal_log("video: no screen\n");
		if (s_fd >= 0) {
			close(s_fd);
			s_fd = -1;
		}
	}
	else {
		pal_log("video: %dx%d %d Hz, nearest filter %s\n", s_mode.hdisplay, s_mode.vdisplay, s_mode.vrefresh,
			s_has_filter ? "available" : "not available");
	}
	pthread_create(&s_thread, NULL, present_thread, NULL);
	pal_thread_setup(s_thread, cpu, 0);
	return ok;
}

void pal_video_close(void)
{
	pthread_mutex_lock(&s_mx);
	s_quit = 1;
	pthread_cond_broadcast(&s_cv);
	pthread_mutex_unlock(&s_mx);
	pthread_join(s_thread, NULL);
	if (s_fd >= 0) {
		close(s_fd);
		s_fd = -1;
	}
}

void pal_video_size(int *w, int *h, int *hz)
{
	*w = s_mode.hdisplay;
	*h = s_mode.vdisplay;
	*hz = (int)s_mode.vrefresh;
}

void pal_video_set_scale(int mode)
{
	s_scale_mode = (mode == 1) ? 1 : 0;
}

int pal_video_scale(void)
{
	return s_scale_mode;
}

int pal_video_busy(void)
{
	return s_busy;
}

void pal_video_wait(void)
{
	pthread_mutex_lock(&s_mx);
	while (s_busy) {
		pthread_cond_wait(&s_cv_done, &s_mx);
	}
	pthread_mutex_unlock(&s_mx);
}

static void post(void (*fn)(const void *), const void *arg, int lines)
{
	pthread_mutex_lock(&s_mx);
	while (s_busy) {
		pthread_cond_wait(&s_cv_done, &s_mx);
	}
	s_busy = 1;
	s_job_fn = fn;
	s_job_arg = arg;
	s_job_lines = lines;
	pthread_cond_signal(&s_cv);
	pthread_mutex_unlock(&s_mx);
}

static int s_lines = 400;

/* the machine tells how many lines its picture has before it composes (app: g_geom.lines) */
void pal_video_set_lines(int lines)
{
	s_lines = lines;
}

/* g_comp_async: run this frame's composite on the present thread, then show the picture */
int pal_video_post_composite(void (*fn)(const void *), const void *arg)
{
	post(fn, arg, s_lines);
	s_job_posted = 1;
	return 1;
}

/* 1 once after a composite was handed over: that picture is already on its way to the screen */
int pal_video_take_job(void)
{
	const int v = s_job_posted;

	s_job_posted = 0;
	return v;
}

/* show the standing picture as it is now (drawn by the caller, not by a composite) */
void pal_video_present(int lines)
{
	post(NULL, NULL, lines);
}

#include "video_ui.inc"
