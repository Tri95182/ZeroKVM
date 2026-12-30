#include "edid.h"
#include <string.h>

/*
 * 720p first: it fits two CSI lanes with room to spare, every source knows
 * it, and it is close to 4 source pixels per screen pixel. The small modes
 * make the source draw bigger text. 1080p is 30 Hz, since two lanes can't
 * carry 1080p60.
 */
const struct edid_mode edid_modes[EDID_MODES] = {
	{ "1280x720",  1280, 720,  60, 7425, 110, 40, 220, 5, 5, 20, 4, 1 },
	{ "800x600",   800,  600,  60, 4000, 40, 128, 88, 1, 4, 23, 0, 1 },
	{ "640x480",   640,  480,  60, 2518, 16, 96, 48, 10, 2, 33, 1, 0 },
	{ "1920x1080", 1920, 1080, 30, 7425, 88, 44, 148, 4, 5, 36, 34, 1 },
};

static void dtd(uint8_t *d, const struct edid_mode *m)
{
	int hbl = m->hfp + m->hsync + m->hbp, vbl = m->vfp + m->vsync + m->vbp;

	d[0] = m->clock_10khz & 0xff;
	d[1] = m->clock_10khz >> 8;
	d[2] = m->w & 0xff;
	d[3] = hbl & 0xff;
	d[4] = (m->w >> 8) << 4 | hbl >> 8;
	d[5] = m->h & 0xff;
	d[6] = vbl & 0xff;
	d[7] = (m->h >> 8) << 4 | vbl >> 8;
	d[8] = m->hfp & 0xff;
	d[9] = m->hsync & 0xff;
	d[10] = (m->vfp & 15) << 4 | (m->vsync & 15);
	d[11] = (m->hfp >> 8) << 6 | (m->hsync >> 8) << 4 | (m->vfp >> 4) << 2 | m->vsync >> 4;
	/* No physical size: the source then keeps its text at 100%. */
	d[17] = m->positive_sync ? 0x1e : 0x18;
}

static void checksum(uint8_t *b)
{
	uint8_t sum = 0;

	for (int i = 0; i < 127; i++)
		sum += b[i];
	b[127] = -sum;
}

void edid_build(int preset, uint8_t out[EDID_SIZE])
{
	static const uint8_t header[8] = { 0, 255, 255, 255, 255, 255, 255, 0 };
	static const uint8_t srgb[10] = { 0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54 };
	const struct edid_mode *m = &edid_modes[preset];
	uint8_t *b = out, *x = out + 128, *p;

	memset(out, 0, EDID_SIZE);
	memcpy(b, header, 8);
	b[8] = 0x31;		/* "LNX", the maker Linux tools use */
	b[9] = 0xd8;
	/* Its own product code per mode, so a source keeps its settings for each apart. */
	b[10] = 0x90 + preset;
	b[11] = 0xc7;
	b[16] = 1;		/* week, year 2026 */
	b[17] = 2026 - 1990;
	b[18] = 1;
	b[19] = 3;
	b[20] = 0x80;		/* digital */
	b[23] = 120;		/* gamma 2.2 */
	b[24] = 0x0e;		/* RGB, sRGB, first timing is preferred */
	memcpy(b + 25, srgb, 10);
	b[35] = 0x20;		/* 640x480 at 60 */
	if (m->w == 800)
		b[35] |= 0x01;	/* 800x600 at 60 */
	memset(b + 38, 1, 16);
	dtd(b + 54, m);
	/* Limits: 24 to 61 Hz, 15 to 68 kHz, 80 MHz. This keeps 1080p60 out. */
	memcpy(b + 72, (const uint8_t[18]){ 0, 0, 0, 0xfd, 0, 24, 61, 15, 68, 8, 0,
		10, 32, 32, 32, 32, 32, 32 }, 18);
	memcpy(b + 90, "\0\0\0\xfc\0ZeroKVM\n     ", 18);
	b[93 + 18] = 0x10;	/* unused descriptor */
	b[126] = 1;
	checksum(b);

	/*
	 * CEA block. The HDMI vendor block makes this an HDMI sink. There is no
	 * audio block on purpose: the source would move its sound here, and
	 * the adapter's sound isn't wired to anything.
	 */
	x[0] = 2;
	x[1] = 3;
	/* No overscan, so the source doesn't shrink the picture. One native timing, above. */
	x[3] = 0x81;
	p = x + 4;
	if (m->vic && m->vic != 1) {
		*p++ = 0x42;
		*p++ = m->vic;
		*p++ = 1;
	}	/* 640x480 needs no entry: every sink takes it */
	memcpy(p, "\x65\x03\x0c\x00\x10\x00", 6);
	p += 6;
	/* Video capability: never overscans. It doesn't promise to follow an RGB range switch. */
	memcpy(p, "\xe2\x00\x0a", 3);
	p += 3;
	x[2] = p - x;
	checksum(x);
}

void edid_build_usb(int preset, uint8_t out[EDID_USB_SIZE])
{
	uint8_t both[EDID_SIZE];

	edid_build(preset, both);
	both[126] = 0;
	checksum(both);
	memcpy(out, both, EDID_USB_SIZE);
}
