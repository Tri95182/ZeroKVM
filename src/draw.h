/* Text and boxes on a 320x170 RGB565 canvas. */
#pragma once
#include <stdint.h>
#include "platform.h"

#define RGB(r, g, b) (uint16_t)(((r) & 0xf8) << 8 | ((g) & 0xfc) << 3 | (b) >> 3)

enum font { SMALL, BIG };	/* 6x12 and 8x16 */

void fill(uint16_t *c, int x, int y, int w, int h, uint16_t col);
void shade(uint16_t *c, int x, int y, int w, int h);
void outline(uint16_t *c, int x, int y, int w, int h, uint16_t col);
int text_width(enum font f, const char *s);
void text(uint16_t *c, int x, int y, enum font f, const char *s, uint16_t col);
void text_mid(uint16_t *c, int x, int y, enum font f, const char *s, uint16_t col);
