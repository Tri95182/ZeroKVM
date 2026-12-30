/*
 * Area averaging, so that small text greys out instead of losing strokes.
 *
 * Two passes per screen row: add up the source rows under it (the compiler
 * turns that loop into NEON), then the source columns under each pixel.
 * Below one source pixel per screen pixel this is plain pixel repeat.
 */
#include "scale.h"
#include <string.h>

#define MAX_W 1920
#define MAX_DW 640
#define SLOW_ROWS 2

struct span { int first, last, wfirst, wmid, wlast; };	/* weights add up to about 65536 */

static struct span make_span(double a, double b, int limit)
{
	struct span s;
	double n;

	s.first = (int)a;
	s.last = (int)b;
	if ((double)s.last == b && s.last > s.first)
		s.last--;
	if (s.last >= limit)
		s.last = limit - 1;
	if (s.first > s.last)
		s.first = s.last;
	n = 65536.0 / (b - a);
	if (s.first == s.last) {
		s.wfirst = 65536;
		s.wmid = s.wlast = 0;
	} else {
		s.wfirst = (int)((s.first + 1 - a) * n);
		s.wmid = (int)n;
		s.wlast = 65536 - s.wfirst - s.wmid * (s.last - s.first - 1);
	}
	return s;
}

struct matrix { int yo, ys, rv, gu, gv, bu; };	/* 13-bit fractions */

static struct matrix pick_matrix(const struct frame *f)
{
	double ky = f->full_range ? 1.0 : 255.0 / 219, kc = f->full_range ? 1.0 : 255.0 / 224;
	double kr = f->bt709 ? 0.2126 : 0.299, kb = f->bt709 ? 0.0722 : 0.114, kg = 1 - kr - kb;
	struct matrix m;

	m.yo = f->full_range ? 0 : 16;
	m.ys = (int)(ky * 8192 + .5);
	m.rv = (int)(2 * (1 - kr) * kc * 8192 + .5);
	m.bu = (int)(2 * (1 - kb) * kc * 8192 + .5);
	m.gu = (int)(2 * (1 - kb) * kb / kg * kc * 8192 + .5);
	m.gv = (int)(2 * (1 - kr) * kr / kg * kc * 8192 + .5);
	return m;
}

static inline int clamp8(int v)
{
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

static inline void to_rgb(const struct matrix *m, int y, int u, int v, int *r, int *g, int *b)
{
	int l = (y - m->yo) * m->ys + 4096;

	u -= 128;
	v -= 128;
	*r = clamp8((l + m->rv * v) >> 13);
	*g = clamp8((l - m->gu * u - m->gv * v) >> 13);
	*b = clamp8((l + m->bu * u) >> 13);
}

static void add_row(uint16_t *restrict acc, const uint8_t *restrict src, int n, uint8_t w)
{
	for (int i = 0; i < n; i++)
		acc[i] += src[i] * w;
}

static void add_row565(uint16_t *restrict r, uint16_t *restrict g, uint16_t *restrict b,
		       const uint16_t *restrict src, int n, int w)
{
	for (int i = 0; i < n; i++) {
		r[i] += (src[i] >> 11) * w;
		g[i] += (src[i] >> 5 & 63) * w;
		b[i] += (src[i] & 31) * w;
	}
}

/* The same averaging as below, for a picture that already is RGB565. */
static void scale_565(const struct frame *f, const struct view *v, uint16_t *dst, int dst_w)
{
	static uint16_t r[MAX_W], g[MAX_W], b[MAX_W];
	static struct span xs[MAX_DW];
	double stepx = v->sw / v->dw, stepy = v->sh / v->dh;
	int x0, n, prev_first = -1, prev_last = -1;

	for (int i = 0; i < v->dw; i++)
		xs[i] = make_span(v->sx + i * stepx, v->sx + (i + 1) * stepx, f->w);
	x0 = xs[0].first;
	n = xs[v->dw - 1].last + 1 - x0;
	for (int j = 0; j < v->dh; j++) {
		struct span ys = make_span(v->sy + j * stepy, v->sy + (j + 1) * stepy, f->h);
		uint16_t *out = dst + (v->dy + j) * dst_w + v->dx;
		int left = 256;

		if (ys.first == ys.last && ys.first == prev_first && ys.last == prev_last) {
			memcpy(out, out - dst_w, v->dw * 2);
			continue;
		}
		prev_first = ys.first;
		prev_last = ys.last;
		memset(r, 0, n * 2);
		memset(g, 0, n * 2);
		memset(b, 0, n * 2);
		for (int y = ys.first; y <= ys.last; y++) {
			int w = y == ys.last ? left : y == ys.first ? ys.wfirst >> 8 : ys.wmid >> 8;

			if (w > left)
				w = left;
			left -= w;
			add_row565(r, g, b, (const uint16_t *)(f->data + (size_t)y * f->stride) + x0, n, w);
		}
		for (int i = 0; i < v->dw; i++) {
			const struct span *s = &xs[i];
			int a = s->first - x0, z = s->last - x0;
			/* Up to 63 * 256 * 65536, so 32 bits hold it. */
			uint32_t R = r[a] * (uint32_t)s->wfirst, G = g[a] * (uint32_t)s->wfirst,
				B = b[a] * (uint32_t)s->wfirst;

			for (int k = a + 1; k < z; k++) {
				R += r[k] * (uint32_t)s->wmid;
				G += g[k] * (uint32_t)s->wmid;
				B += b[k] * (uint32_t)s->wmid;
			}
			if (z > a) {
				R += r[z] * (uint32_t)s->wlast;
				G += g[z] * (uint32_t)s->wlast;
				B += b[z] * (uint32_t)s->wlast;
			}
			out[i] = (R + (1 << 23)) >> 24 << 11 | (G + (1 << 23)) >> 24 << 5 | (B + (1 << 23)) >> 24;
		}
	}
}

void scale_frame(const struct frame *f, const struct view *v, uint16_t *dst, int dst_w)
{
	static uint16_t acc[MAX_W * 2];
	static uint8_t rowbuf[MAX_W * 2], luma[MAX_W], cb[MAX_W / 2], cr[MAX_W / 2];
	static struct span xs[MAX_DW];
	const struct matrix m = pick_matrix(f);
	int x0, x1, n, prev_first = -1, prev_last = -1;
	double stepx = v->sw / v->dw, stepy = v->sh / v->dh;

	if (v->dw <= 0 || v->dw > MAX_DW || v->dh <= 0 || f->w > MAX_W)
		return;
	if (f->format == PIX_RGB565) {
		scale_565(f, v, dst, dst_w);
		return;
	}
	for (int i = 0; i < v->dw; i++)
		xs[i] = make_span(v->sx + i * stepx, v->sx + (i + 1) * stepx, f->w);
	/* Only the columns in view, from an even one. */
	x0 = xs[0].first & ~1;
	x1 = (xs[v->dw - 1].last + 2) & ~1;
	if (x1 > f->w)
		x1 = f->w & ~1;
	n = (x1 - x0) * 2;

	for (int j = 0; j < v->dh; j++) {
		struct span ys = make_span(v->sy + j * stepy, v->sy + (j + 1) * stepy, f->h);
		uint16_t *out = dst + (v->dy + j) * dst_w + v->dx;
		int rows = ys.last - ys.first + 1;

		if (rows == 1 && ys.first == prev_first && ys.last == prev_last) {
			/* Zoomed in past 1:1: the same source row again. */
			memcpy(out, out - dst_w, v->dw * 2);
			continue;
		}
		prev_first = ys.first;
		prev_last = ys.last;

		if (rows == 1) {
			memcpy(rowbuf, f->data + (size_t)ys.first * f->stride + x0 * 2, n);
		} else {
			int left = 256;

			memset(acc, 0, n * 2);
			if (f->slow_reads && rows > SLOW_ROWS) {
				for (int k = 0; k < SLOW_ROWS; k++) {
					int y = ys.first + (2 * k + 1) * rows / (2 * SLOW_ROWS);

					memcpy(rowbuf, f->data + (size_t)y * f->stride + x0 * 2, n);
					add_row(acc, rowbuf, n, 256 / SLOW_ROWS);
				}
			} else {
				for (int y = ys.first; y <= ys.last; y++) {
					int w = y == ys.first ? ys.wfirst >> 8 :
						y == ys.last ? left : ys.wmid >> 8;

					if (w > left)
						w = left;
					if (w > 255)
						w = 255;
					left -= w;
					add_row(acc, f->data + (size_t)y * f->stride + x0 * 2, n, w);
				}
			}
			for (int i = 0; i < n; i++)
				rowbuf[i] = acc[i] >> 8;
		}
		for (int i = 0; i < n / 4; i++) {
			cb[i] = rowbuf[i * 4];
			luma[i * 2] = rowbuf[i * 4 + 1];
			cr[i] = rowbuf[i * 4 + 2];
			luma[i * 2 + 1] = rowbuf[i * 4 + 3];
		}
		for (int i = 0; i < v->dw; i++) {
			const struct span *s = &xs[i];
			int a = s->first - x0, b = s->last - x0;
			int c0 = a / 2, c1 = b / 2, cn = c1 - c0 + 1;
			unsigned y = luma[a] * s->wfirst, u = 0, w = 0;
			int r, g, bl;

			for (int k = a + 1; k < b; k++)
				y += luma[k] * s->wmid;
			if (b > a)
				y += luma[b] * s->wlast;
			for (int k = c0; k <= c1; k++) {
				u += cb[k];
				w += cr[k];
			}
			to_rgb(&m, (y + 32768) >> 16, (u + cn / 2) / cn, (w + cn / 2) / cn, &r, &g, &bl);
			out[i] = (r & 0xf8) << 8 | (g & 0xfc) << 3 | bl >> 3;
		}
	}
}

uint32_t frame_rgb(const struct frame *f, int x, int y)
{
	const struct matrix m = pick_matrix(f);
	const uint8_t *p = f->data + (size_t)y * f->stride + (x & ~1) * 2;
	int r, g, b;

	if (f->format == PIX_RGB565) {
		uint16_t c = ((const uint16_t *)(f->data + (size_t)y * f->stride))[x];

		r = c >> 11;
		g = c >> 5 & 63;
		b = c & 31;
		return (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
	}
	to_rgb(&m, p[1 + (x & 1) * 2], p[0], p[2], &r, &g, &b);
	return r << 16 | g << 8 | b;
}
