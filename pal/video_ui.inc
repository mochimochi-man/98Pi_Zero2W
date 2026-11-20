/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * video_ui.inc - the settings window's plane (part of video_drm.c).
 *
 * A second plane over the machine's picture, the screen's own size, ARGB with alpha: the display controller blends
 * it, so the machine's picture stays where it is underneath. The window is drawn into ordinary memory (reading
 * scan-out memory back, as blending does, is slow) and what changed is copied to the scan-out buffer. The pointer
 * is the controller's cursor plane: moving it redraws nothing. */
typedef struct {
	uint32_t	handle, fb_id, pitch;
	UINT32		*map;
	size_t		size;
} UiBuf;

static uint32_t s_ui_plane;
static PlaneProps s_upp;
static UiBuf s_ui_buf[1];
static int s_ui_ready, s_ui_shown;
static UINT32 *s_ui_draw;			/* what the window draws into */
static UINT32 *s_ui_prev;			/* what the scan-out buffer holds */
static uint32_t s_cur_handle;
static int s_cur_on;

static int make_ui_buf(UiBuf *b, int w, int h)
{
	struct drm_mode_create_dumb cd;
	struct drm_mode_map_dumb md;
	uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };

	memset(&cd, 0, sizeof(cd));
	cd.width = (uint32_t)w;
	cd.height = (uint32_t)h;
	cd.bpp = 32;
	if (drmIoctl(s_fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd)) {
		return -1;
	}
	b->handle = cd.handle;
	b->pitch = cd.pitch;
	b->size = (size_t)cd.size;
	handles[0] = cd.handle;
	pitches[0] = cd.pitch;
	if (drmModeAddFB2(s_fd, (uint32_t)w, (uint32_t)h, DRM_FORMAT_ARGB8888, handles, pitches, offsets, &b->fb_id, 0)) {
		return -1;
	}
	memset(&md, 0, sizeof(md));
	md.handle = cd.handle;
	if (drmIoctl(s_fd, DRM_IOCTL_MODE_MAP_DUMB, &md)) {
		return -1;
	}
	b->map = (UINT32 *)mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, s_fd, (off_t)md.offset);
	if (b->map == MAP_FAILED) {
		b->map = NULL;
		return -1;
	}
	memset(b->map, 0, b->size);
	return 0;
}

/* an overlay plane of our CRTC that takes ARGB */
static uint32_t find_overlay(void)
{
	drmModeRes *res = drmModeGetResources(s_fd);
	drmModePlaneRes *pres;
	uint32_t found = 0, k;
	int crtc_index = -1, i;

	if (res == NULL) {
		return 0;
	}
	for (i = 0; i < res->count_crtcs; i++) {
		if (res->crtcs[i] == s_crtc) {
			crtc_index = i;
		}
	}
	drmModeFreeResources(res);
	pres = drmModeGetPlaneResources(s_fd);
	if (pres == NULL || crtc_index < 0) {
		return 0;
	}
	for (k = 0; k < pres->count_planes && !found; k++) {
		drmModePlane *p = drmModeGetPlane(s_fd, pres->planes[k]);
		uint64_t overlay = 0;

		if (p == NULL) {
			continue;
		}
		if (p->plane_id != s_plane && (p->possible_crtcs & (1u << crtc_index)) && plane_has_format(p, DRM_FORMAT_ARGB8888) &&
		    prop_id(p->plane_id, DRM_MODE_OBJECT_PLANE, "type", &overlay, "Overlay")) {
			drmModeObjectProperties *props = drmModeObjectGetProperties(s_fd, p->plane_id, DRM_MODE_OBJECT_PLANE);
			const uint32_t tid = prop_id(p->plane_id, DRM_MODE_OBJECT_PLANE, "type", NULL, NULL);
			uint32_t n;

			for (n = 0; props && n < props->count_props; n++) {
				if (props->props[n] == tid && props->prop_values[n] == overlay) {
					found = p->plane_id;
				}
			}
			if (props) {
				drmModeFreeObjectProperties(props);
			}
		}
		drmModeFreePlane(p);
	}
	drmModeFreePlaneResources(pres);
	return found;
}

/* the pointer: an arrow, white with a dark edge */
static int inside_arrow(float x, float y)
{
	static const float px[7] = { 0.0f, 0.0f, 4.0f, 7.0f, 9.5f, 6.5f, 11.5f }, py[7] = { 0.0f, 16.0f, 12.5f, 19.0f, 18.0f, 11.5f, 11.5f };
	int i, j, in = 0;

	for (i = 0, j = 6; i < 7; j = i++) {
		if (((py[i] > y) != (py[j] > y)) && (x < (px[j] - px[i]) * (y - py[i]) / (py[j] - py[i]) + px[i])) {
			in = !in;
		}
	}
	return in;
}

static void draw_cursor(UINT32 *px, float scale)
{
	int x, y, sx, sy;

	for (y = 0; y < 64; y++) {
		for (x = 0; x < 64; x++) {
			unsigned fill = 0, edge = 0, a, v;

			for (sy = 0; sy < 4; sy++) {
				for (sx = 0; sx < 4; sx++) {
					const float fx = ((float)x + ((float)sx + 0.5f) / 4.0f) / scale - 1.5f;
					const float fy = ((float)y + ((float)sy + 0.5f) / 4.0f) / scale - 1.5f;
					const int in = inside_arrow(fx, fy);

					fill += (unsigned)in;
					edge += (unsigned)(in || inside_arrow(fx - 1.0f, fy) || inside_arrow(fx + 1.0f, fy) || inside_arrow(fx, fy - 1.0f) ||
							   inside_arrow(fx, fy + 1.0f) || inside_arrow(fx - 0.7f, fy - 0.7f) || inside_arrow(fx + 0.7f, fy + 0.7f) ||
							   inside_arrow(fx - 0.7f, fy + 0.7f) || inside_arrow(fx + 0.7f, fy - 0.7f));
				}
			}
			a = edge * 255 / 16;
			v = fill * 255 / 16;			/* white where the arrow is, dark around it; times alpha */
			px[y * 64 + x] = (a << 24) | (v << 16) | (v << 8) | v;
		}
	}
}

/* 0: the window's plane is there; its size in *w, *h */
int pal_video_ui_open(int *w, int *h)
{
	struct drm_mode_create_dumb cd;
	struct drm_mode_map_dumb md;
	UINT32 *cur;

	if (s_fd < 0) {
		return -1;
	}
	*w = s_mode.hdisplay;
	*h = s_mode.vdisplay;
	if (s_ui_ready) {
		return 0;
	}
	s_ui_plane = find_overlay();
	if (!s_ui_plane) {
		pal_log("video: no plane for the window\n");
		return -1;
	}
	s_upp.fb_id = prop_id(s_ui_plane, DRM_MODE_OBJECT_PLANE, "FB_ID", NULL, NULL);
	s_upp.crtc_id = prop_id(s_ui_plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID", NULL, NULL);
	s_upp.src_x = prop_id(s_ui_plane, DRM_MODE_OBJECT_PLANE, "SRC_X", NULL, NULL);
	s_upp.src_y = prop_id(s_ui_plane, DRM_MODE_OBJECT_PLANE, "SRC_Y", NULL, NULL);
	s_upp.src_w = prop_id(s_ui_plane, DRM_MODE_OBJECT_PLANE, "SRC_W", NULL, NULL);
	s_upp.src_h = prop_id(s_ui_plane, DRM_MODE_OBJECT_PLANE, "SRC_H", NULL, NULL);
	s_upp.crtc_x = prop_id(s_ui_plane, DRM_MODE_OBJECT_PLANE, "CRTC_X", NULL, NULL);
	s_upp.crtc_y = prop_id(s_ui_plane, DRM_MODE_OBJECT_PLANE, "CRTC_Y", NULL, NULL);
	s_upp.crtc_w = prop_id(s_ui_plane, DRM_MODE_OBJECT_PLANE, "CRTC_W", NULL, NULL);
	s_upp.crtc_h = prop_id(s_ui_plane, DRM_MODE_OBJECT_PLANE, "CRTC_H", NULL, NULL);
	if (make_ui_buf(&s_ui_buf[0], *w, *h) || (s_ui_draw = (UINT32 *)malloc((size_t)*w * (size_t)*h * 4)) == NULL ||
	    (s_ui_prev = (UINT32 *)calloc((size_t)*w * (size_t)*h, 4)) == NULL) {
		pal_log("video: no memory for the window\n");
		return -1;
	}
	memset(&cd, 0, sizeof(cd));
	cd.width = cd.height = 64;
	cd.bpp = 32;
	memset(&md, 0, sizeof(md));
	if (drmIoctl(s_fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) == 0) {
		md.handle = cd.handle;
		if (drmIoctl(s_fd, DRM_IOCTL_MODE_MAP_DUMB, &md) == 0) {
			cur = (UINT32 *)mmap(NULL, (size_t)cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, s_fd, (off_t)md.offset);
			if (cur != MAP_FAILED) {
				draw_cursor(cur, (float)*h / 1080.0f * 1.25f);
				munmap(cur, (size_t)cd.size);
				s_cur_handle = cd.handle;
			}
		}
	}
	s_ui_ready = 1;
	return 0;
}

UINT32 *pal_video_ui_begin(void)
{
	return s_ui_draw;
}

/* what is on the screen: 0 nothing, 1 the whole plane (the window), 2 only s_ui_clip of it (the lamps) */
static int s_ui_clip[4];

#ifdef PAL_LOG
static void ui_dump(void)
{
	if (getenv("PAL_UI_DUMP")) {			/* the window as drawn, for a look at it from a shell */
		FILE *f = fopen(getenv("PAL_UI_DUMP"), "wb");

		if (f) {
			fwrite(s_ui_draw, 4, (size_t)s_mode.hdisplay * (size_t)s_mode.vdisplay, f);
			fclose(f);
		}
	}
}
#endif

/* put the plane on the screen, showing the rectangle x, y, w, h of the buffer at its own place */
static void ui_show_rect(int x, int y, int w, int h)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();

	if (req == NULL) {
		return;
	}
	drmModeAtomicAddProperty(req, s_ui_plane, s_upp.fb_id, s_ui_buf[0].fb_id);
	drmModeAtomicAddProperty(req, s_ui_plane, s_upp.crtc_id, s_crtc);
	drmModeAtomicAddProperty(req, s_ui_plane, s_upp.src_x, (uint64_t)x << 16);
	drmModeAtomicAddProperty(req, s_ui_plane, s_upp.src_y, (uint64_t)y << 16);
	drmModeAtomicAddProperty(req, s_ui_plane, s_upp.src_w, (uint64_t)w << 16);
	drmModeAtomicAddProperty(req, s_ui_plane, s_upp.src_h, (uint64_t)h << 16);
	drmModeAtomicAddProperty(req, s_ui_plane, s_upp.crtc_x, (uint64_t)x);
	drmModeAtomicAddProperty(req, s_ui_plane, s_upp.crtc_y, (uint64_t)y);
	drmModeAtomicAddProperty(req, s_ui_plane, s_upp.crtc_w, (uint64_t)w);
	drmModeAtomicAddProperty(req, s_ui_plane, s_upp.crtc_h, (uint64_t)h);
	if (drmModeAtomicCommit(s_fd, req, 0, NULL) == 0) {
		if (w == s_mode.hdisplay && h == s_mode.vdisplay) {
			s_ui_shown = 1;
		}
		else {
			s_ui_shown = 2;
			s_ui_clip[0] = x;
			s_ui_clip[1] = y;
			s_ui_clip[2] = w;
			s_ui_clip[3] = h;
		}
	}
	else {
		pal_log("video: window commit failed (%s)\n", strerror(errno));
	}
	drmModeAtomicFree(req);
}

/* copy what differs between the drawing and the scan-out buffer */
static void ui_flush(void)
{
	UiBuf *b = &s_ui_buf[0];
	const int w = s_mode.hdisplay, h = s_mode.vdisplay;
	int y;

	for (y = 0; y < h; y++) {
		const UINT32 *now = s_ui_draw + (size_t)y * w;
		UINT32 *was = s_ui_prev + (size_t)y * w;
		int x0, x1;

		if (!memcmp(now, was, (size_t)w * 4)) {
			continue;
		}
		for (x0 = 0; now[x0] == was[x0]; x0++) {
		}
		for (x1 = w; now[x1 - 1] == was[x1 - 1]; x1--) {
		}
		memcpy((UINT8 *)b->map + (size_t)y * b->pitch + (size_t)x0 * 4, now + x0, (size_t)(x1 - x0) * 4);
		memcpy(was + x0, now + x0, (size_t)(x1 - x0) * 4);
	}
}

/* Show what was drawn. Scan-out memory is not cached and slow to write (a whole 1920 x 1080 picture takes a tenth
 * of a second), so only what differs from the picture shown is written: each row's changed span, found against a
 * copy in ordinary memory. One buffer stays on the screen; the window changes little from frame to frame, and a
 * row that is half old and half new for one refresh does not show. */
void pal_video_ui_end(void)
{
	if (!s_ui_ready) {
		return;
	}
#ifdef PAL_LOG
	ui_dump();
#endif
	ui_flush();
	if (s_ui_shown != 1) {				/* put the plane on the screen */
		ui_show_rect(0, 0, s_mode.hdisplay, s_mode.vdisplay);
	}
}

/* Change a small rectangle of the plane alone: what was drawn there goes to the scan-out buffer and to the copy of it,
 * without looking at the rest (the lamps, from the machine's thread, every time one changes). */
void pal_video_ui_patch(int x, int y, int w, int h)
{
	const int sw = s_mode.hdisplay, sh = s_mode.vdisplay;
	UiBuf *b = &s_ui_buf[0];
	int r;

	if (!s_ui_ready) {
		return;
	}
	if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > sw || y + h > sh) {
		return;
	}
	for (r = y; r < y + h; r++) {
		memcpy((UINT8 *)b->map + (size_t)r * b->pitch + (size_t)x * 4, s_ui_draw + (size_t)r * sw + x, (size_t)w * 4);
		memcpy(s_ui_prev + (size_t)r * sw + x, s_ui_draw + (size_t)r * sw + x, (size_t)w * 4);
	}
#ifdef PAL_LOG
	ui_dump();
#endif
	if (s_ui_shown == 0) {
		ui_show_rect(x, y, w, h);
	}
}

/* The window is closed but something small stays: the whole drawing goes to the scan-out buffer once, the pointer goes,
 * and the plane shows only the rectangle x, y, w, h (the rest of the screen is not read for it). */
void pal_video_ui_keep(int x, int y, int w, int h)
{
	if (!s_ui_ready) {
		return;
	}
	if (s_cur_on) {
		drmModeSetCursor(s_fd, s_crtc, 0, 0, 0);
		s_cur_on = 0;
	}
	if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > s_mode.hdisplay || y + h > s_mode.vdisplay) {
		return;
	}
#ifdef PAL_LOG
	ui_dump();
#endif
	ui_flush();
	if (s_ui_shown != 2 || s_ui_clip[0] != x || s_ui_clip[1] != y || s_ui_clip[2] != w || s_ui_clip[3] != h) {
		ui_show_rect(x, y, w, h);
	}
}

/* take the window (and the pointer) off the screen */
void pal_video_ui_hide(void)
{
	drmModeAtomicReq *req;

	if (s_cur_on) {
		drmModeSetCursor(s_fd, s_crtc, 0, 0, 0);
		s_cur_on = 0;
	}
	if (!s_ui_ready || !s_ui_shown) {
		return;
	}
	req = drmModeAtomicAlloc();
	if (req == NULL) {
		return;
	}
	drmModeAtomicAddProperty(req, s_ui_plane, s_upp.fb_id, 0);
	drmModeAtomicAddProperty(req, s_ui_plane, s_upp.crtc_id, 0);
	drmModeAtomicCommit(s_fd, req, 0, NULL);
	drmModeAtomicFree(req);
	s_ui_shown = 0;
}

void pal_video_cursor(int x, int y)
{
	if (s_fd < 0 || !s_cur_handle) {
		return;
	}
	if (!s_cur_on) {
		drmModeSetCursor(s_fd, s_crtc, s_cur_handle, 64, 64);
		s_cur_on = 1;
	}
	drmModeMoveCursor(s_fd, s_crtc, x - 1, y - 1);
}
