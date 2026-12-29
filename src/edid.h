/* The display description (EDID) that the source reads, one per mode we ask for. */
#pragma once
#include <stdint.h>

struct edid_mode {
	const char *label;
	int w, h, hz;
	int clock_10khz;
	int hfp, hsync, hbp, vfp, vsync, vbp;
	int vic;		/* CEA-861 code, 0 if it has none */
	int positive_sync;
};

#define EDID_MODES 4
#define EDID_SIZE 256
extern const struct edid_mode edid_modes[EDID_MODES];
void edid_build(int preset, uint8_t out[EDID_SIZE]);
