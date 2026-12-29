/* Scale part of a UYVY picture onto an RGB565 screen. */
#pragma once
#include <stdint.h>
#include "capture.h"

struct view {
	double sx, sy, sw, sh;	/* source rectangle, in source pixels */
	int dx, dy, dw, dh;	/* where it goes on the screen */
};

void scale_frame(const struct frame *f, const struct view *v, uint16_t *dst, int dst_w);
/* One pixel as 0xRRGGBB. */
uint32_t frame_rgb(const struct frame *f, int x, int y);
