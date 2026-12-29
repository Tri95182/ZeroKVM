#include "draw.h"
#include "font.h"
#include <string.h>

static inline int inside(int x, int y)
{
	return x >= 0 && y >= 0 && x < SCREEN_W && y < SCREEN_H;
}

void fill(uint16_t *c, int x, int y, int w, int h, uint16_t col)
{
	for (int j = y; j < y + h; j++)
		for (int i = x; i < x + w; i++)
			if (inside(i, j))
				c[j * SCREEN_W + i] = col;
}

/* Darken what is there to a quarter, so text on it reads. */
void shade(uint16_t *c, int x, int y, int w, int h)
{
	for (int j = y; j < y + h; j++)
		for (int i = x; i < x + w; i++)
			if (inside(i, j))
				c[j * SCREEN_W + i] = (c[j * SCREEN_W + i] >> 2) & 0x39e7;
}

void outline(uint16_t *c, int x, int y, int w, int h, uint16_t col)
{
	fill(c, x, y, w, 1, col);
	fill(c, x, y + h - 1, w, 1, col);
	fill(c, x, y, 1, h, col);
	fill(c, x + w - 1, y, 1, h, col);
}

int text_width(enum font f, const char *s)
{
	return strlen(s) * (f == BIG ? 8 : 6);
}

void text(uint16_t *c, int x, int y, enum font f, const char *s, uint16_t col)
{
	int w = f == BIG ? 8 : 6, h = f == BIG ? 16 : 12;

	for (; *s; s++, x += w) {
		int g = (unsigned char)*s;
		const uint8_t *rows;

		if (g < 32 || g > 126)
			g = '?';
		rows = f == BIG ? font_big[g - 32] : font_small[g - 32];
		for (int j = 0; j < h; j++)
			for (int i = 0; i < w; i++)
				if (rows[j] & 0x80 >> i && inside(x + i, y + j))
					c[(y + j) * SCREEN_W + x + i] = col;
	}
}

void text_mid(uint16_t *c, int x, int y, enum font f, const char *s, uint16_t col)
{
	text(c, x - text_width(f, s) / 2, y, f, s, col);
}
