/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * gfx.c - drawing for the menu (gfx.h). Shapes are anti-aliased by coverage; text is rendered from the outline
 * fonts built into the program (third_party/fonts, M PLUS 1p) through stb_truetype, each glyph kept once per size. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "gfx.h"

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb_truetype.h"
#pragma GCC diagnostic pop

extern const unsigned char ui_font_regular_start[], ui_font_medium_start[];

/* ---- pixels ---- */
/* src over dst, both premultiplied; cov 0..255 scales the source */
static inline uint32_t over(uint32_t dst, uint32_t argb, unsigned cov)
{
	const unsigned a = ((argb >> 24) * cov + 127) / 255;
	unsigned r, g, b, ia;

	if (a == 0) {
		return dst;
	}
	r = (((argb >> 16) & 255) * a + 127) / 255;
	g = (((argb >> 8) & 255) * a + 127) / 255;
	b = ((argb & 255) * a + 127) / 255;
	if (a == 255) {
		return 0xff000000u | (r << 16) | (g << 8) | b;
	}
	ia = 255 - a;
	return ((a + ((dst >> 24) * ia + 127) / 255) << 24) |
	       ((r + (((dst >> 16) & 255) * ia + 127) / 255) << 16) |
	       ((g + (((dst >> 8) & 255) * ia + 127) / 255) << 8) |
	       (b + ((dst & 255) * ia + 127) / 255);
}

static inline unsigned cov_of(float d)		/* d: how far inside the edge, in pixels */
{
	return (d <= 0.0f) ? 0 : (d >= 1.0f) ? 255 : (unsigned)(d * 255.0f + 0.5f);
}

void gfx_surface(Surface *s, uint32_t *px, int w, int h, int stride)
{
	s->px = px;
	s->w = w;
	s->h = h;
	s->stride = stride;
	gfx_unclip(s);
}

void gfx_unclip(Surface *s)
{
	s->cx0 = s->cy0 = 0;
	s->cx1 = s->w;
	s->cy1 = s->h;
}

void gfx_clip(Surface *s, int x, int y, int w, int h)
{
	s->cx0 = (x < 0) ? 0 : x;
	s->cy0 = (y < 0) ? 0 : y;
	s->cx1 = (x + w > s->w) ? s->w : x + w;
	s->cy1 = (y + h > s->h) ? s->h : y + h;
}

void gfx_clear(Surface *s, uint32_t argb)
{
	const uint32_t v = over(0, argb, 255);
	int x, y;

	for (y = 0; y < s->h; y++) {
		uint32_t *row = s->px + (size_t)y * s->stride;

		for (x = 0; x < s->w; x++) {
			row[x] = v;
		}
	}
}

void gfx_fill(Surface *s, int x, int y, int w, int h, uint32_t argb)
{
	int x0 = x, y0 = y, x1 = x + w, y1 = y + h, i, j;

	if (x0 < s->cx0) x0 = s->cx0;
	if (y0 < s->cy0) y0 = s->cy0;
	if (x1 > s->cx1) x1 = s->cx1;
	if (y1 > s->cy1) y1 = s->cy1;
	for (j = y0; j < y1; j++) {
		uint32_t *row = s->px + (size_t)j * s->stride;

		for (i = x0; i < x1; i++) {
			row[i] = over(row[i], argb, 255);
		}
	}
}

/* coverage of pixel (i, j) by the rounded rectangle; `in` shrinks it (for the hole of a frame) */
static inline unsigned round_cov(int i, int j, int x, int y, int w, int h, float r)
{
	const float px = (float)i + 0.5f, py = (float)j + 0.5f;
	const float cx = (px < x + r) ? x + r : (px > x + w - r) ? x + w - r : px;
	const float cy = (py < y + r) ? y + r : (py > y + h - r) ? y + h - r : py;
	const float dx = px - cx, dy = py - cy;

	if (dx == 0.0f && dy == 0.0f) {
		return 255;
	}
	if (dx == 0.0f || dy == 0.0f) {		/* beside a straight edge */
		return cov_of(r + 0.5f - (float)fabs(dx + dy));
	}
	return cov_of(r + 0.5f - sqrtf(dx * dx + dy * dy));
}

void gfx_round(Surface *s, int x, int y, int w, int h, int r, uint32_t argb)
{
	int x0 = x, y0 = y, x1 = x + w, y1 = y + h, i, j;

	if (r * 2 > w) r = w / 2;
	if (r * 2 > h) r = h / 2;
	if (r <= 0) {
		gfx_fill(s, x, y, w, h, argb);
		return;
	}
	if (x0 < s->cx0) x0 = s->cx0;
	if (y0 < s->cy0) y0 = s->cy0;
	if (x1 > s->cx1) x1 = s->cx1;
	if (y1 > s->cy1) y1 = s->cy1;
	for (j = y0; j < y1; j++) {
		uint32_t *row = s->px + (size_t)j * s->stride;
		const int edge = (j < y + r || j >= y + h - r);

		for (i = x0; i < x1; i++) {
			const unsigned c = (edge && (i < x + r || i >= x + w - r)) ? round_cov(i, j, x, y, w, h, (float)r) : 255;

			if (c) {
				row[i] = over(row[i], argb, c);
			}
		}
	}
}

void gfx_frame(Surface *s, int x, int y, int w, int h, int r, int t, uint32_t argb)
{
	int x0 = x, y0 = y, x1 = x + w, y1 = y + h, i, j;
	const float ro = (float)r, ri = (r - t > 0) ? (float)(r - t) : 0.0f;

	if (x0 < s->cx0) x0 = s->cx0;
	if (y0 < s->cy0) y0 = s->cy0;
	if (x1 > s->cx1) x1 = s->cx1;
	if (y1 > s->cy1) y1 = s->cy1;
	for (j = y0; j < y1; j++) {
		uint32_t *row = s->px + (size_t)j * s->stride;
		const int band = (j < y + t + r || j >= y + h - t - r);

		for (i = x0; i < x1; i++) {
			unsigned c;

			if (!band && i >= x + t && i < x + w - t) {
				i = x + w - t - 1;		/* the hollow middle */
				continue;
			}
			c = round_cov(i, j, x, y, w, h, ro);
			if (c) {
				const unsigned hole = (i >= x + t && i < x + w - t && j >= y + t && j < y + h - t)
					? round_cov(i, j, x + t, y + t, w - 2 * t, h - 2 * t, ri) : 0;

				c = c * (255 - hole) / 255;
				if (c) {
					row[i] = over(row[i], argb, c);
				}
			}
		}
	}
}

void gfx_line(Surface *s, float x0, float y0, float x1, float y1, float t, uint32_t argb)
{
	const float hw = t * 0.5f, dx = x1 - x0, dy = y1 - y0, len2 = dx * dx + dy * dy;
	int bx0 = (int)floorf(((x0 < x1) ? x0 : x1) - hw - 1), bx1 = (int)ceilf(((x0 > x1) ? x0 : x1) + hw + 1);
	int by0 = (int)floorf(((y0 < y1) ? y0 : y1) - hw - 1), by1 = (int)ceilf(((y0 > y1) ? y0 : y1) + hw + 1);
	int i, j;

	if (bx0 < s->cx0) bx0 = s->cx0;
	if (by0 < s->cy0) by0 = s->cy0;
	if (bx1 > s->cx1) bx1 = s->cx1;
	if (by1 > s->cy1) by1 = s->cy1;
	for (j = by0; j < by1; j++) {
		uint32_t *row = s->px + (size_t)j * s->stride;

		for (i = bx0; i < bx1; i++) {
			const float px = (float)i + 0.5f - x0, py = (float)j + 0.5f - y0;
			float u = (len2 > 0.0f) ? (px * dx + py * dy) / len2 : 0.0f, ex, ey;
			unsigned c;

			u = (u < 0.0f) ? 0.0f : (u > 1.0f) ? 1.0f : u;
			ex = px - u * dx;
			ey = py - u * dy;
			c = cov_of(hw + 0.5f - sqrtf(ex * ex + ey * ey));
			if (c) {
				row[i] = over(row[i], argb, c);
			}
		}
	}
}

void gfx_disc(Surface *s, float cx, float cy, float r, uint32_t argb)
{
	gfx_line(s, cx, cy, cx, cy, r * 2.0f, argb);
}

void gfx_blit565(Surface *s, int x, int y, int w, int h, const uint16_t *src, int sw, int sh, int sstride_px)
{
	int i, j;

	for (j = 0; j < h; j++) {
		const int yy = y + j;
		const uint16_t *srow;
		uint32_t *row;

		if (yy < s->cy0 || yy >= s->cy1) {
			continue;
		}
		srow = src + (size_t)(j * sh / h) * sstride_px;
		row = s->px + (size_t)yy * s->stride;
		for (i = 0; i < w; i++) {
			const int xx = x + i;

			if (xx >= s->cx0 && xx < s->cx1) {
				const unsigned v = srow[i * sw / w];

				row[xx] = 0xff000000u | (((v >> 11) * 255 / 31) << 16) | ((((v >> 5) & 63) * 255 / 63) << 8) | ((v & 31) * 255 / 31);
			}
		}
	}
}

/* ---- text ---- */
#define GLYPH_SLOTS	2048		/* a power of two */

typedef struct {
	uint32_t	key;		/* codepoint | size << 21 | font << 29; 0 = empty */
	unsigned char	*bitmap;	/* w x h coverage */
	short		w, h, xoff, yoff;	/* yoff from the baseline */
	float		advance;
} Glyph;

static stbtt_fontinfo s_font[2];
static Glyph s_glyph[GLYPH_SLOTS];
static int s_ready;

void gfx_init(void)
{
	if (s_ready) {
		return;
	}
	stbtt_InitFont(&s_font[FONT_REGULAR], ui_font_regular_start, 0);
	stbtt_InitFont(&s_font[FONT_MEDIUM], ui_font_medium_start, 0);
	s_ready = 1;
}

static float font_scale(int font, int size)
{
	/* size: the height of the capital letters' line box, as other programs count a "pixel size" */
	return stbtt_ScaleForMappingEmToPixels(&s_font[font], (float)size);
}

static const Glyph *glyph_of(uint32_t cp, int size, int font)
{
	const uint32_t key = cp | ((uint32_t)size << 21) | ((uint32_t)font << 29) | 0x80000000u;
	uint32_t at = (key * 2654435761u) >> 21;
	Glyph *g;
	int n, x0, y0, x1, y1, adv, lsb, gi;
	float sc;

	for (n = 0; n < GLYPH_SLOTS; n++, at++) {
		g = &s_glyph[at & (GLYPH_SLOTS - 1)];
		if (g->key == key) {
			return g;
		}
		if (g->key == 0) {
			break;
		}
	}
	if (n == GLYPH_SLOTS) {			/* full: start over (the menu uses a few hundred) */
		for (n = 0; n < GLYPH_SLOTS; n++) {
			free(s_glyph[n].bitmap);
		}
		memset(s_glyph, 0, sizeof(s_glyph));
		g = &s_glyph[(key * 2654435761u) >> 21 & (GLYPH_SLOTS - 1)];
	}
	sc = font_scale(font, size);
	gi = stbtt_FindGlyphIndex(&s_font[font], (int)cp);
	stbtt_GetGlyphHMetrics(&s_font[font], gi, &adv, &lsb);
	stbtt_GetGlyphBitmapBox(&s_font[font], gi, sc, sc, &x0, &y0, &x1, &y1);
	g->key = key;
	g->w = (short)(x1 - x0);
	g->h = (short)(y1 - y0);
	g->xoff = (short)x0;
	g->yoff = (short)y0;
	g->advance = (float)adv * sc;
	g->bitmap = NULL;
	if (g->w > 0 && g->h > 0) {
		g->bitmap = (unsigned char *)malloc((size_t)g->w * (size_t)g->h);
		if (g->bitmap) {
			stbtt_MakeGlyphBitmap(&s_font[font], g->bitmap, g->w, g->h, g->w, sc, sc, gi);
		}
	}
	return g;
}

static uint32_t utf8_next(const unsigned char **pp)
{
	const unsigned char *p = *pp;
	uint32_t c = *p++;
	int more = (c >= 0xf0) ? 3 : (c >= 0xe0) ? 2 : (c >= 0xc0) ? 1 : 0;

	if (c >= 0x80) {
		if (more == 0) {
			c = 0xfffd;
		}
		else {
			c &= (0x3f >> more);
			while (more-- && (*p & 0xc0) == 0x80) {
				c = (c << 6) | (*p++ & 0x3f);
			}
		}
	}
	*pp = p;
	return c;
}

int gfx_line_height(int size)
{
	return size + size * 2 / 5;
}

int gfx_text_width(const char *utf8, int size, int font)
{
	const unsigned char *p = (const unsigned char *)utf8;
	float x = 0.0f;

	gfx_init();
	while (*p) {
		x += glyph_of(utf8_next(&p), size, font)->advance;
	}
	return (int)(x + 0.99f);
}

int gfx_text(Surface *s, int x, int y, const char *utf8, int size, int font, uint32_t argb, int max_w)
{
	const unsigned char *p = (const unsigned char *)utf8;
	float pen = (float)x, limit = 1e9f;
	int ascent, descent, gap, base, cut = 0;

	gfx_init();
	stbtt_GetFontVMetrics(&s_font[font], &ascent, &descent, &gap);
	base = y + (int)((float)ascent * font_scale(font, size) + 0.5f);
	if (max_w > 0 && gfx_text_width(utf8, size, font) > max_w) {
		limit = (float)(x + max_w - gfx_text_width("\xe2\x80\xa6", size, font));
		cut = 1;
	}
	while (*p) {
		const Glyph *g = glyph_of(utf8_next(&p), size, font);
		int gx, gy, i, j;

		if (pen + g->advance > limit) {
			break;
		}
		gx = (int)(pen + 0.5f) + g->xoff;
		gy = base + g->yoff;
		if (g->bitmap) {
			for (j = 0; j < g->h; j++) {
				const int yy = gy + j;
				uint32_t *row;

				if (yy < s->cy0 || yy >= s->cy1) {
					continue;
				}
				row = s->px + (size_t)yy * s->stride;
				for (i = 0; i < g->w; i++) {
					const unsigned c = g->bitmap[j * g->w + i];
					const int xx = gx + i;

					if (c && xx >= s->cx0 && xx < s->cx1) {
						row[xx] = over(row[xx], argb, c);
					}
				}
			}
		}
		pen += g->advance;
	}
	if (cut) {
		pen = (float)gfx_text(s, (int)(pen + 0.5f), y, "\xe2\x80\xa6", size, font, argb, 0);
	}
	return (int)(pen + 0.5f);
}
