/*
 * A picture, wherever it came from. Every source hands over this, and
 * everything that shows or sends pictures takes it.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum pixels {
	PIX_UYVY,		/* the C790 */
	PIX_RGB565,		/* the USB monitor; little-endian, two bytes a pixel */
};

struct rect { int x, y, w, h; };

struct frame {
	const uint8_t *data;
	enum pixels format;
	int w, h, stride;	/* stride in bytes */
	bool bt709, full_range;	/* for UYVY */
	bool slow_reads;	/* uncached memory: read as few rows as possible */
	struct rect changed;	/* since the frame before; the whole picture if unknown */
	uint32_t serial;	/* a new one for each picture */
};
