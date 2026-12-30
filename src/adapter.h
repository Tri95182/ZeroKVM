/*
 * An HDMI-to-USB adapter as a source. Computers see such an adapter as a
 * webcam (USB Video Class), so this takes any of those. It needs the side
 * switch on Host, which leaves the USB keyboard no way out: keys go over
 * Bluetooth meanwhile.
 */
#pragma once
#include <stddef.h>
#include "source.h"

#define ADAPTER_BUFS 4

enum adapter_state {
	AD_NONE,		/* not plugged in */
	AD_STARTING,		/* there, and no picture yet */
	AD_SILENT,		/* started, but nothing arrives */
	AD_FAILED,		/* see error */
	AD_STREAMING,
};

struct adapter {
	struct source s;
	int fd;
	enum adapter_state state;
	char error[80];
	int preset;			/* the size to ask for: index into edid_modes */
	bool jpeg;			/* else YUYV */
	int w, h, stride;
	struct { uint8_t *map; uint32_t len; } buf[ADAPTER_BUFS];
	int nbufs, held;		/* held: the newest picture, or -1 */
	uint32_t held_bytes;
	unsigned long unpacked;		/* which picture out holds */
	int64_t last_ms;
	void *tj;			/* unpacks JPEG */
	uint8_t *planes, *pix;		/* its output, and that as UYVY */
	size_t planes_size, pix_size;
	struct frame out;
};

void adapter_init(struct adapter *a, int preset);
