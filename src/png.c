/* A PNG without compression: no zlib needed, and quick on a slow CPU. */
#include "png.h"
#include "scale.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t crc_table[256];

static uint32_t crc(uint32_t c, const uint8_t *p, size_t n)
{
	while (n--)
		c = crc_table[(c ^ *p++) & 255] ^ c >> 8;
	return c;
}

static void be32(uint8_t *p, uint32_t v)
{
	p[0] = v >> 24;
	p[1] = v >> 16;
	p[2] = v >> 8;
	p[3] = v;
}

static void chunk(FILE *o, const char *type, const uint8_t *data, size_t n)
{
	uint8_t b[4];
	uint32_t c;

	be32(b, n);
	fwrite(b, 1, 4, o);
	fwrite(type, 1, 4, o);
	if (n)
		fwrite(data, 1, n, o);
	c = crc(0xffffffff, (const uint8_t *)type, 4);
	be32(b, ~crc(c, data, n));
	fwrite(b, 1, 4, o);
}

bool png_save(const char *path, const struct frame *f)
{
	/* One stored block per row: its header, the filter byte, the pixels. */
	size_t row = 1 + f->w * 3, len = 2 + f->h * (5 + row) + 4;
	uint8_t *z = malloc(len), *p = z, head[13] = { 0 };
	uint32_t a = 1, b = 0;
	bool ok;
	FILE *o;

	if (!z)
		return false;
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;

		for (int k = 0; k < 8; k++)
			c = c & 1 ? 0xedb88320 ^ c >> 1 : c >> 1;
		crc_table[i] = c;
	}
	*p++ = 0x78;
	*p++ = 0x01;
	for (int y = 0; y < f->h; y++) {
		uint8_t *start;

		*p++ = y == f->h - 1;
		*p++ = row & 255;
		*p++ = row >> 8;
		*p++ = ~row & 255;
		*p++ = (~row >> 8) & 255;
		start = p;
		*p++ = 0;
		for (int x = 0; x < f->w; x++) {
			uint32_t c = frame_rgb(f, x, y);

			*p++ = c >> 16;
			*p++ = c >> 8;
			*p++ = c;
		}
		for (; start < p; start++) {
			a = (a + *start) % 65521;
			b = (b + a) % 65521;
		}
	}
	be32(p, b << 16 | a);

	o = fopen(path, "wbe");
	if (!o) {
		free(z);
		return false;
	}
	fwrite("\x89PNG\r\n\x1a\n", 1, 8, o);
	be32(head, f->w);
	be32(head + 4, f->h);
	head[8] = 8;
	head[9] = 2;
	chunk(o, "IHDR", head, 13);
	chunk(o, "IDAT", z, len);
	chunk(o, "IEND", NULL, 0);
	ok = !ferror(o);
	ok &= fclose(o) == 0;
	if (!ok)
		remove(path);
	free(z);
	return ok;
}
