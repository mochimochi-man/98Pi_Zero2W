/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * gfx.h - drawing for the menu: anti-aliased shapes and text on a picture of the screen's own size.
 * The picture is ARGB8888 with the colours multiplied by alpha (what a DRM plane blends); colours are given to the
 * calls as plain 0xAARRGGBB. */
#ifndef UI_GFX_H
#define UI_GFX_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
	uint32_t	*px;
	int		w, h;
	int		stride;			/* in pixels */
	int		cx0, cy0, cx1, cy1;	/* drawing is kept inside [cx0, cx1) x [cy0, cy1) */
} Surface;

enum { FONT_REGULAR, FONT_MEDIUM };

void	gfx_init(void);					/* the fonts built into the program */
void	gfx_surface(Surface *s, uint32_t *px, int w, int h, int stride);
void	gfx_clip(Surface *s, int x, int y, int w, int h);
void	gfx_unclip(Surface *s);
void	gfx_clear(Surface *s, uint32_t argb);		/* replaces what is there (no blending) */
void	gfx_fill(Surface *s, int x, int y, int w, int h, uint32_t argb);
void	gfx_round(Surface *s, int x, int y, int w, int h, int r, uint32_t argb);
void	gfx_frame(Surface *s, int x, int y, int w, int h, int r, int t, uint32_t argb);	/* an outline t thick */
void	gfx_line(Surface *s, float x0, float y0, float x1, float y1, float t, uint32_t argb);
void	gfx_disc(Surface *s, float cx, float cy, float r, uint32_t argb);
/* text in UTF-8, its top at y; returns the x after it. max_w > 0: cut with an ellipsis to fit that width */
int	gfx_text(Surface *s, int x, int y, const char *utf8, int size, int font, uint32_t argb, int max_w);
int	gfx_text_width(const char *utf8, int size, int font);
int	gfx_line_height(int size);
/* an RGB565 picture, enlarged or reduced into the rectangle (nearest) */
void	gfx_blit565(Surface *s, int x, int y, int w, int h, const uint16_t *src, int sw, int sh, int sstride_px);

#ifdef __cplusplus
}
#endif

#endif
