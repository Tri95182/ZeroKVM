/*
 * Tests for the DisplayLink part (src/dl.c), on any machine: make test-dl
 *
 *	dl_test				all the checks
 *	dl_test fuzz [rounds] [seed]	random and damaged streams
 *	dl_test bench			speed of this machine
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "../src/dl.c"		/* to look at its memory */
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static int checks;

#define CHECK(x) do {							\
	checks++;							\
	if (!(x)) {							\
		fprintf(stderr, "%s:%d: failed: %s\n", __func__, __LINE__, #x);	\
		exit(1);						\
	}								\
} while (0)

static uint32_t rng_state = 1;

static uint32_t rnd(uint32_t below)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 17;
	rng_state ^= rng_state << 5;
	return (uint32_t)((uint64_t)rng_state * below >> 32);
}

static void *must(void *p)
{
	if (!p) {
		perror("memory");
		exit(1);
	}
	return p;
}

/* A stream being written, as a driver on the computer would */

struct out { uint8_t *p; size_t len, room; };

static void b(struct out *o, uint8_t v)
{
	if (o->len == o->room) {
		o->room = o->room ? o->room * 2 : 4096;
		o->p = must(realloc(o->p, o->room));
	}
	o->p[o->len++] = v;
}

static void b2(struct out *o, uint16_t v)
{
	b(o, v >> 8);
	b(o, v);
}

static void head(struct out *o, uint8_t op, uint32_t addr, uint8_t count)
{
	b(o, 0xaf);
	b(o, op);
	b(o, addr >> 16);
	b2(o, addr);
	b(o, count);
}

static void reg(struct out *o, uint8_t r, uint8_t v)
{
	b(o, 0xaf);
	b(o, 0x20);
	b(o, r);
	b(o, v);
}

static void reg2(struct out *o, uint8_t r, uint16_t v)
{
	reg(o, r, v >> 8);
	reg(o, r + 1, v);
}

static void reg3(struct out *o, uint8_t r, uint32_t v)
{
	reg(o, r, v >> 16);
	reg2(o, r + 1, v);
}

/* The chip counts with a shift register, so the computer sends where it will be. */
static uint16_t lfsr(int steps)
{
	uint16_t v = 0xffff;

	while (steps--)
		v = v << 1 | ((v >> 15 ^ v >> 4 ^ v >> 2 ^ v >> 1) & 1);
	return v;
}

/* Linux's order of a mode set, with 1280x720-like blanking around any size. */
static void mode_set(struct out *o, int w, int h)
{
	int hfp = 110, hsync = 40, hbp = 220, vfp = 5, vsync = 5, vbp = 20;
	int htotal = w + hfp + hsync + hbp, vtotal = h + vfp + vsync + vbp;

	reg(o, 0xff, 0);
	reg(o, 0x00, 0);
	reg3(o, 0x20, 0);
	reg3(o, 0x26, 2 * w * h);
	reg2(o, 0x01, lfsr(hsync + hbp));
	reg2(o, 0x03, lfsr(hsync + hbp + w));
	reg2(o, 0x05, lfsr(vsync + vbp));
	reg2(o, 0x07, lfsr(vsync + vbp + h));
	reg2(o, 0x09, lfsr(htotal - 1));
	reg2(o, 0x0b, lfsr(1));
	reg2(o, 0x0d, lfsr(hsync + 1));
	reg2(o, 0x0f, w);
	reg2(o, 0x11, lfsr(vtotal));
	reg2(o, 0x13, lfsr(0));
	reg2(o, 0x15, lfsr(vsync));
	reg2(o, 0x17, h);
	reg(o, 0x1b, 7425 * 2 & 255);
	reg(o, 0x1c, 7425 * 2 >> 8);
	reg(o, 0x1f, 0);
	reg(o, 0xff, 0xff);
	/* One pixel copied onto itself. */
	head(o, 0x6a, 0, 1);
	b(o, 0);
	b2(o, 0);
}

static void set_blank(struct out *o, uint8_t v)
{
	reg(o, 0xff, 0);
	reg(o, 0x1f, v);
	reg(o, 0xff, 0xff);
}

static uint16_t px_at(const struct frame *f, int x, int y)
{
	const uint8_t *p = f->data + y * f->stride + x * 2;

	return p[0] | p[1] << 8;
}

static uint16_t mem16(struct dl *d, uint32_t addr)
{
	return d->mem[addr & MEM_MASK] | d->mem[(addr + 1) & MEM_MASK] << 8;
}

static bool rect_is(const struct frame *f, int x, int y, int w, int h)
{
	return f->changed.x == x && f->changed.y == y && f->changed.w == w && f->changed.h == h;
}

static struct dl *with_mode(int w, int h)
{
	struct dl *d = must(dl_new());
	struct out o = { 0 };
	struct frame f;

	mode_set(&o, w, h);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_ON);
	CHECK(dl_picture(d, &f) && rect_is(&f, 0, 0, w, h));
	CHECK(f.w == w && f.h == h && f.stride == w * 2 && f.format == PIX_RGB565);
	CHECK(!dl_picture(d, &f));
	CHECK(dl_errors(d) == 0);
	free(o.p);
	return d;
}

/*
 * A row the way Linux sends it: alternating pixels as they are and a repeat
 * count, up to 256 pixels a command, in transfers of 65024 bytes that are
 * filled up with 0xaf when no command fits any more.
 */
#define TRANSFER 65024

static void linux_row(struct out *o, const uint16_t *px, int n, uint32_t addr)
{
	int at = 0;

	while (at < n) {
		int room = TRANSFER - o->len % TRANSFER, total = 0, limit;
		size_t total_at;

		if (room <= 11) {
			while (room--)
				b(o, 0xaf);
			continue;
		}
		limit = n - at < 256 ? n - at : 256;
		if (limit > (room - 1 - 7) / 2)
			limit = (room - 1 - 7) / 2;
		total_at = o->len + 5;
		head(o, 0x6b, addr + at * 2, 0);
		while (total < limit) {
			size_t count_at = o->len;
			int raw = 0, same = 0;

			b(o, 0);
			while (total < limit && !same) {
				b2(o, px[at + total]);
				raw++;
				total++;
				while (total < limit && px[at + total] == px[at + total - 1]) {
					same++;
					total++;
				}
			}
			o->p[count_at] = raw;
			if (same)
				b(o, same);
		}
		o->p[total_at] = total;
		at += total;
	}
}

static void linux_rect(struct out *o, const uint16_t *px, int w, int x1, int y1, int x2, int y2)
{
	for (int y = y1; y < y2; y++)
		linux_row(o, px + y * w + x1, x2 - x1, (y * w + x1) * 2);
	if (o->len % TRANSFER)
		b(o, 0xaf);
}

/* A picture with noise, flat parts and runs in between. */
static uint16_t *random_picture(int w, int h)
{
	uint16_t *px = must(malloc(w * h * 2)), v = 0;

	for (int i = 0; i < w * h; i++) {
		int kind = (i / 700) % 4;

		if (kind == 0 || (kind == 1 && !rnd(5)) || !rnd(700))
			v = rnd(65536);
		px[i] = v;
	}
	return px;
}

static bool same_picture(const struct frame *f, const uint16_t *px)
{
	for (int y = 0; y < f->h; y++)
		for (int x = 0; x < f->w; x++)
			if (px_at(f, x, y) != px[y * f->w + x]) {
				fprintf(stderr, "pixel %d,%d is %04x, not %04x\n", x, y,
					px_at(f, x, y), px[y * f->w + x]);
				return false;
			}
	return true;
}

/*
 * A table to compress with. For 16 bits (from state 8): 0 is the pixel
 * before again, 1 and 16 bits (lowest first) is what to add to it. For 8
 * bits (from state 0) the same with 8.
 */
#define T_ENTRIES 40

static void table_entry(struct out *o, uint16_t c0, int j0, uint16_t c1, int j1)
{
	b2(o, c0);
	b(o, 0);
	b(o, j0 >> 4);
	b(o, (j0 & 15) << 4 | (j1 & 15));
	b2(o, c1);
	b(o, 0);
	b(o, j1 >> 4);
}

static void table_head(struct out *o, int entries)
{
	b(o, 0xaf);
	b(o, 0xe0);
	b2(o, 0x2638);
	b2(o, 0x71cd);
	b2(o, 0);
	b2(o, entries);
}

static void load_table(struct out *o)
{
	table_head(o, T_ENTRIES);
	for (int i = 0; i < T_ENTRIES; i++) {
		if (i == 0)
			table_entry(o, 0, 0, 0, 25);
		else if (i == 8)
			table_entry(o, 0, 0, 0, 9);
		else if (i >= 9 && i < 25)
			table_entry(o, 0, i == 24 ? 0 : i + 1, 1 << (i - 9), i == 24 ? 0 : i + 1);
		else if (i >= 25 && i < 33)
			table_entry(o, 0, i == 32 ? 0 : i + 1, 1 << (i - 25), i == 32 ? 0 : i + 1);
		else
			table_entry(o, 0, 0, 0, 0);
	}
}

static void packed(struct out *o, const uint16_t *px, int n, uint32_t addr, int bits)
{
	uint16_t before = 0;
	uint32_t acc = 0;
	int have = 0;

	head(o, bits == 16 ? 0x78 : 0x70, addr, n);
	for (int i = 0; i < n; i++) {
		uint16_t diff = px[i] - before;

		if (bits == 8)
			diff &= 255;
		acc |= (diff ? 1 | (uint32_t)diff << 1 : 0) << have;
		have += diff ? 1 + bits : 1;
		before = px[i];
		while (have >= 8) {
			b(o, acc);
			acc >>= 8;
			have -= 8;
		}
	}
	if (have)
		b(o, acc);
}

/* The tests */

static void test_control(void)
{
	struct dl *d = must(dl_new());
	uint8_t edid[256], r[DL_REPLY_MAX], got[256];
	static const uint8_t key[16] = { 0x57, 0xcd, 0xdc, 0xa7, 0x1c, 0x88, 0x5e, 0x15,
					 0x60, 0xfe, 0xc6, 0x97, 0x16, 0x3d, 0x47, 0xf2 };
	uint8_t ram[4] = { 1, 2, 3, 4 };
	int sum = 0;

	for (int i = 0; i < 256; i++)
		edid[i] = i * 7 + 3;

	/* Nothing to read yet: Linux only looks at the second byte, and sees zeros. */
	CHECK(dl_control(d, 0xc0, 2, 0, 0xa1, 2, NULL, r) == 2 && r[0] == 1 && r[1] == 0);

	/* A byte at a time, as Linux does. */
	dl_set_edid(d, edid, 256);
	for (int i = 0; i < 256; i++) {
		CHECK(dl_control(d, 0xc0, 2, i << 8, 0xa1, 2, NULL, r) == 2);
		CHECK(r[0] == 0);
		got[i] = r[1];
	}
	CHECK(!memcmp(got, edid, 256));
	/* 63 at a time, the offset big-endian. */
	CHECK(dl_control(d, 0xc0, 2, 0x8000, 0x10a1, 64, NULL, r) == 64);
	CHECK(r[0] == 0 && !memcmp(r + 1, edid + 128, 63));
	CHECK(dl_control(d, 0xc0, 2, 0, 0x10a1, 65535, NULL, r) == 256);
	/* Past the end. */
	CHECK(dl_control(d, 0xc0, 2, 0xff00, 0xa1, 3, NULL, r) == 3 && r[0] == 1);
	CHECK(dl_control(d, 0xc0, 2, 0x0001, 0xa1, 2, NULL, r) == 2 && r[0] == 1);
	CHECK(dl_control(d, 0xc0, 2, 0xffff, 0xa1, 2, NULL, r) == 2 && r[0] == 1);
	CHECK(dl_control(d, 0xc0, 2, 0, 0xa1, 0, NULL, r) == 0);
	CHECK(dl_control(d, 0xc0, 2, 0, 0xa2, 2, NULL, r) == -1);
	dl_set_edid(d, edid, 128);
	CHECK(dl_control(d, 0xc0, 2, 0x7f00, 0xa1, 2, NULL, r) == 2 && r[0] == 0 && r[1] == edid[127]);
	CHECK(dl_control(d, 0xc0, 2, 0x8000, 0xa1, 2, NULL, r) == 2 && r[0] == 1);

	CHECK(dl_control(d, 0xc0, 6, 0, 0, 4, NULL, r) == 4);
	CHECK(r[3] == 0xf0 && r[2] == 0 && r[1] == 0x50 && r[0] == 0);
	CHECK(dl_control(d, 0xc0, 6, 0, 0, 2, NULL, r) == 2);

	/* The descriptor, and its checksum worked out the way the reference does. */
	CHECK(dl_control(d, 0x80, 6, 0x5f00, 0, 256, NULL, r) == 26);
	CHECK(r[0] == 26 && r[1] == 0x5f && r[2] == 1 && r[3] == 0 && r[4] == 24);
	CHECK(r[5] == 0 && r[6] == 2 && r[7] == 4);
	CHECK((r[8] | r[9] << 8 | r[10] << 16) == 1920 * 1080);
	for (int i = 2; i < 26; i++) {
		sum = (-((r[i] ^ sum) & 1) & 0x101e) ^ sum;
		for (int k = 1; k < 8; k++)
			sum = (-(((r[i] >> k) ^ (sum >> 1)) & 1) & 0x101e) ^ (sum >> 1);
		sum >>= 1;
	}
	CHECK(dl_control(d, 0xc0, 5, 0, 2, 4, NULL, r) == 4);
	CHECK((r[0] | r[1] << 8 | r[2] << 16 | r[3] << 24) == sum);
	CHECK(dl_control(d, 0x80, 6, 0x5f00, 0, 5, NULL, r) == 5);

	CHECK(dl_control(d, 0x40, 0x12, 0, 0, 16, key, NULL) == 0);
	CHECK(dl_control(d, 0x40, 0x14, 0, 0, 0, NULL, NULL) == 0);
	CHECK(dl_control(d, 0x40, 3, 0, 0x1234, 4, ram, NULL) == 0);
	CHECK(dl_control(d, 0xc0, 4, 0, 0x1234, 4, NULL, r) == 4 && !memcmp(r, ram, 4));
	CHECK(dl_control(d, 0x40, 3, 0, 0xfffe, 4, ram, NULL) == 0);
	CHECK(dl_control(d, 0xc0, 4, 0, 0xfffe, 4, NULL, r) == 4 && !r[0] && !r[3]);

	CHECK(dl_control(d, 0xc0, 0x13, 0, 0, 4, NULL, r) == 0);

	CHECK(dl_control(d, 0xc0, 0x77, 0, 0, 4, NULL, r) == -1);
	CHECK(dl_control(d, 0x40, 0x77, 0, 0, 0, NULL, NULL) == -1);
	CHECK(dl_control(d, 0x80, 6, 0x0100, 0, 18, NULL, r) == -1);
	CHECK(dl_control(d, 0xc1, 6, 0, 0, 4, NULL, r) == -1);
	dl_free(d);
}

static void test_mode(void)
{
	struct dl *d = must(dl_new());
	struct out o = { 0 };
	struct frame f;

	CHECK(dl_state(d) == DL_NO_MODE && !dl_picture(d, &f));
	mode_set(&o, 1280, 720);
	/* All but the last register write and the dummy copy. */
	dl_feed(d, o.p, o.len - 9 - 4);
	CHECK(dl_state(d) == DL_NO_MODE);
	dl_feed(d, o.p + o.len - 13, 13);
	CHECK(dl_state(d) == DL_ON);
	CHECK(dl_picture(d, &f) && f.w == 1280 && f.h == 720 && f.stride == 2560);
	CHECK(f.serial == 1 && !dl_picture(d, &f));

	/* The same mode again changes nothing. */
	dl_feed(d, o.p, o.len);
	CHECK(!dl_picture(d, &f));

	/* Off, drawn to meanwhile, and on again: all of it is new. */
	o.len = 0;
	set_blank(&o, 7);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_BLANK && !dl_picture(d, &f));
	o.len = 0;
	head(&o, 0x68, 0, 1);
	b2(&o, 0xf81e);
	set_blank(&o, 0);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_ON && dl_picture(d, &f) && rect_is(&f, 0, 0, 1280, 720));
	CHECK(px_at(&f, 0, 0) == 0xf81e && f.serial == 2);

	/* Another place, wider rows. */
	o.len = 0;
	reg(&o, 0xff, 0);
	reg3(&o, 0x20, 0x100000);
	reg3(&o, 0x23, 4096);
	reg(&o, 0xff, 0xff);
	head(&o, 0x68, 0x100000 + 4096 * 3 + 10, 1);
	b2(&o, 0x1234);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && f.stride == 4096 && px_at(&f, 5, 3) == 0x1234);
	CHECK(rect_is(&f, 0, 0, 1280, 720));

	/* The last base that fits, and the first that doesn't. */
	o.len = 0;
	reg3(&o, 0x20, (1 << 24) - 4096 * 719 - 2560);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_ON);
	o.len = 0;
	reg3(&o, 0x20, (1 << 24) - 4096 * 719 - 2558);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_BAD_MODE && !dl_picture(d, &f));
	o.len = 0;
	reg3(&o, 0x20, 1);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_BAD_MODE);
	o.len = 0;
	reg3(&o, 0x20, 0);
	reg3(&o, 0x23, 2558);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_BAD_MODE);
	o.len = 0;
	reg3(&o, 0x23, 0xffffff);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_BAD_MODE);

	/* Sizes and depths. */
	o.len = 0;
	reg3(&o, 0x23, 0);
	reg(&o, 0, 1);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_ON);
	o.len = 0;
	reg(&o, 0, 0x0a);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_BAD_MODE);
	o.len = 0;
	mode_set(&o, 1920, 1080);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_ON);
	o.len = 0;
	mode_set(&o, 1920, 1081);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_BAD_MODE);
	o.len = 0;
	mode_set(&o, 1922, 1080);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_BAD_MODE);
	CHECK(dl_errors(d) == 0);

	/* No size, and one written through the control pipe. */
	o.len = 0;
	reg2(&o, 0x0f, 0);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_NO_MODE);
	CHECK(dl_control(d, 0x40, 3, 0, 0xc30f, 2, (uint8_t[]){ 2, 0 }, NULL) == 0);
	CHECK(dl_control(d, 0x40, 3, 0, 0xc317, 2, (uint8_t[]){ 1, 0 }, NULL) == 0);
	CHECK(dl_picture(d, &f) && f.w == 512 && f.h == 256);

	/* The computer goes away in the middle of a command. */
	o.len = 0;
	mode_set(&o, 640, 480);
	head(&o, 0x68, 0, 200);
	dl_feed(d, o.p, o.len);
	CHECK(dl_state(d) == DL_ON);
	dl_reset(d);
	CHECK(dl_state(d) == DL_NO_MODE && !dl_picture(d, &f));
	o.len = 0;
	mode_set(&o, 640, 480);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && f.w == 640 && px_at(&f, 0, 0) == 0 && f.serial > 2);
	CHECK(dl_errors(d) == 0);
	free(o.p);
	dl_free(d);
}

/* Every command, in both sizes, with what each should leave in memory. */
static void test_commands(void)
{
	struct dl *d = with_mode(640, 480);
	struct out o = { 0 };
	struct frame f;
	uint16_t px[256];
	const uint32_t low = 0x200000;

	/* As they are: 3 pixels, then 256 (a count of 0). */
	head(&o, 0x68, 1280 * 2 + 20, 3);
	b2(&o, 0x1122);
	b2(&o, 0x3344);
	b2(&o, 0x5566);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && rect_is(&f, 10, 2, 3, 1));
	CHECK(px_at(&f, 10, 2) == 0x1122 && px_at(&f, 11, 2) == 0x3344 && px_at(&f, 12, 2) == 0x5566);
	CHECK(px_at(&f, 9, 2) == 0 && px_at(&f, 13, 2) == 0);
	o.len = 0;
	head(&o, 0x68, 0, 0);
	for (int i = 0; i < 256; i++)
		b2(&o, i * 257 + 1);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && rect_is(&f, 0, 0, 256, 1));
	for (int i = 0; i < 256; i++)
		CHECK(px_at(&f, i, 0) == (uint16_t)(i * 257 + 1));

	/* One value and a count. */
	o.len = 0;
	head(&o, 0x69, 1280 * 5, 10);
	b(&o, 4);
	b2(&o, 0xaabb);
	b(&o, 6);
	b2(&o, 0xccdd);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && rect_is(&f, 0, 5, 10, 1));
	CHECK(px_at(&f, 0, 5) == 0xaabb && px_at(&f, 3, 5) == 0xaabb && px_at(&f, 4, 5) == 0xccdd);
	CHECK(px_at(&f, 9, 5) == 0xccdd && px_at(&f, 10, 5) == 0);

	/* Pixels, repeats, pixels, and a repeat of 0. */
	o.len = 0;
	head(&o, 0x6b, 1280 * 6 + 2, 9);
	b(&o, 2);
	b2(&o, 0x0102);
	b2(&o, 0x0304);
	b(&o, 3);
	b(&o, 1);
	b2(&o, 0x0506);
	b(&o, 0);
	b(&o, 3);
	b2(&o, 7);
	b2(&o, 8);
	b2(&o, 9);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && rect_is(&f, 1, 6, 9, 1));
	{
		static const uint16_t want[] = { 0, 0x102, 0x304, 0x304, 0x304, 0x304, 0x506, 7, 8, 9, 0 };

		for (int i = 0; i < 11; i++)
			CHECK(px_at(&f, i, 6) == want[i]);
	}
	/* 256 the same: one pixel and 255 more. */
	o.len = 0;
	head(&o, 0x6b, 1280 * 7, 0);
	b(&o, 1);
	b2(&o, 0x7788);
	b(&o, 255);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && rect_is(&f, 0, 7, 256, 1));
	CHECK(px_at(&f, 255, 7) == 0x7788 && px_at(&f, 256, 7) == 0);

	/* A copy, one that overlaps itself, and one onto itself. */
	o.len = 0;
	head(&o, 0x6a, 1280 * 9, 0);
	b(&o, 0);
	b2(&o, 0);
	head(&o, 0x6a, 1280 * 9 + 2, 255);
	b(&o, 0);
	b2(&o, 1280 * 9);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && rect_is(&f, 0, 9, 256, 1));
	CHECK(px_at(&f, 0, 9) == 1);
	for (int i = 1; i < 256; i++)
		CHECK(px_at(&f, i, 9) == (uint16_t)((i - 1) * 257 + 1));
	o.len = 0;
	head(&o, 0x6a, 1280 * 9, 0);
	b(&o, 0);
	b2(&o, 1280 * 9);
	b(&o, 0xaf);
	b(&o, 0xa0);
	b(&o, 0xaf);
	b(&o, 0xaf);
	dl_feed(d, o.p, o.len);
	CHECK(!dl_picture(d, &f));

	/* Compressed, before there is a table: skipped, and what follows still works. */
	CHECK(dl_errors(d) == 0);
	o.len = 0;
	head(&o, 0x78, 0, 1);
	head(&o, 0x68, 1280 * 11, 1);
	b2(&o, 0x4321);
	dl_feed(d, o.p, o.len);
	CHECK(dl_errors(d) == 1 && dl_picture(d, &f) && px_at(&f, 0, 11) == 0x4321);

	for (int i = 0; i < 256; i++)
		px[i] = i % 5 ? rnd(65536) : i ? px[i - 1] : 0;
	o.len = 0;
	load_table(&o);
	packed(&o, px, 256, 1280 * 12, 16);
	packed(&o, px, 77, 1280 * 13 + 6, 16);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && rect_is(&f, 0, 12, 256, 2));
	for (int i = 0; i < 256; i++)
		CHECK(px_at(&f, i, 12) == px[i]);
	for (int i = 0; i < 77; i++)
		CHECK(px_at(&f, i + 3, 13) == px[i]);
	CHECK(px_at(&f, 80, 13) == 0);

	/* The 8 bit ones, in their own place: no change to the picture. */
	o.len = 0;
	head(&o, 0x60, low, 3);
	b(&o, 1);
	b(&o, 2);
	b(&o, 3);
	head(&o, 0x61, low + 256, 5);
	b(&o, 2);
	b(&o, 0x44);
	b(&o, 3);
	b(&o, 0x55);
	head(&o, 0x63, low + 512, 6);
	b(&o, 2);
	b(&o, 0x66);
	b(&o, 0x67);
	b(&o, 3);
	b(&o, 1);
	b(&o, 0x68);
	head(&o, 0x62, low + 768, 3);
	b(&o, low >> 16);
	b2(&o, 0);
	packed(&o, px, 256, low + 1024, 8);
	dl_feed(d, o.p, o.len);
	CHECK(!dl_picture(d, &f));
	CHECK(!memcmp(d->mem + low, "\1\2\3\0", 4));
	CHECK(!memcmp(d->mem + low + 256, "DDUUU\0", 6));
	CHECK(!memcmp(d->mem + low + 512, "fggggh\0", 7));
	CHECK(!memcmp(d->mem + low + 768, "\1\2\3\0", 4));
	for (int i = 0; i < 256; i++)
		CHECK(d->mem[low + 1024 + i] == (uint8_t)px[i]);
	CHECK(dl_errors(d) == 1);
	free(o.p);
	dl_free(d);
}

static void test_damage(void)
{
	struct dl *d = with_mode(640, 480);
	struct out o = { 0 };
	struct frame f;

	/* From the end of one row into the next. */
	head(&o, 0x69, 1280 * 11 - 20, 20);
	b(&o, 20);
	b2(&o, 1);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && rect_is(&f, 0, 10, 640, 2));

	/* Two far apart. */
	o.len = 0;
	head(&o, 0x68, 1280 * 100 + 200, 1);
	b2(&o, 1);
	head(&o, 0x68, 1280 * 50 + 400, 1);
	b2(&o, 1);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && rect_is(&f, 100, 50, 101, 51));
	o.len = 0;
	head(&o, 0x68, 1280 * 50 + 400, 1);
	b2(&o, 1);
	head(&o, 0x68, 1280 * 100 + 200, 1);
	b2(&o, 1);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && rect_is(&f, 100, 50, 101, 51));

	/* The very last pixel and one after it, and one well past the picture. */
	o.len = 0;
	head(&o, 0x68, 1280 * 480 - 2, 2);
	b2(&o, 1);
	b2(&o, 1);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && f.changed.y == 479 && f.changed.h == 1);
	CHECK(f.changed.x + f.changed.w == 640);
	o.len = 0;
	head(&o, 0x68, 1280 * 480, 1);
	b2(&o, 1);
	head(&o, 0x68, 0x800000, 1);
	b2(&o, 1);
	dl_feed(d, o.p, o.len);
	CHECK(!dl_picture(d, &f));

	/* Rows further apart than they are wide: between them nothing shows. */
	o.len = 0;
	reg3(&o, 0x20, 0x10000);
	reg3(&o, 0x23, 2048);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && rect_is(&f, 0, 0, 640, 480));
	o.len = 0;
	head(&o, 0x68, 0x10000 + 2048 * 4 + 1280, 1);
	b2(&o, 1);
	head(&o, 0x68, 0x10000 - 2, 1);
	b2(&o, 1);
	dl_feed(d, o.p, o.len);
	CHECK(!dl_picture(d, &f));
	o.len = 0;
	head(&o, 0x68, 0x10000 + 2048 * 4 + 1278, 2);
	b2(&o, 1);
	b2(&o, 1);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && rect_is(&f, 639, 4, 1, 1));
	/* Starts before the picture and reaches into it. */
	o.len = 0;
	head(&o, 0x68, 0x10000 - 2, 2);
	b2(&o, 1);
	b2(&o, 0xbeef);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && rect_is(&f, 0, 0, 1, 1) && px_at(&f, 0, 0) == 0xbeef);
	CHECK(dl_errors(d) == 0);
	free(o.p);
	dl_free(d);
}

/* Writes across the end of graphics memory go on at its start. */
static void test_wrap(void)
{
	struct dl *d = with_mode(640, 480);
	struct out o = { 0 };
	struct frame f;
	uint16_t px[256];

	for (int i = 0; i < 256; i++)
		px[i] = rnd(65536);
	load_table(&o);
	head(&o, 0x68, 0xfffffc, 4);
	for (int i = 0; i < 4; i++)
		b2(&o, 0x100 + i);
	dl_feed(d, o.p, o.len);
	CHECK(dl_picture(d, &f) && rect_is(&f, 0, 0, 2, 1));
	for (int i = 0; i < 4; i++)
		CHECK(mem16(d, 0xfffffc + i * 2) == 0x100 + i);
	/* At an odd address, a pixel is cut in two. */
	for (int op = 0; op < 4; op++) {
		o.len = 0;
		if (op == 0) {
			head(&o, 0x68, 0xffff81, 0);
			for (int i = 0; i < 256; i++)
				b2(&o, px[i]);
		} else if (op == 1) {
			packed(&o, px, 256, 0xffff81, 16);
		} else if (op == 2) {
			head(&o, 0x6a, 0x300000, 0);
			b(&o, 0xff);
			b2(&o, 0xff81);
			head(&o, 0x69, 0xffff81, 0);
			b(&o, 0);
			b2(&o, 0x2345);
			head(&o, 0x6a, 0xffff81, 0);
			b(&o, 0x30);
			b2(&o, 0);
		} else {
			head(&o, 0x63, 0xffff81, 0);
			b(&o, 1);
			b(&o, 9);
			b(&o, 255);
			head(&o, 0x6b, 0xffff81, 0);
			b(&o, 0);
			for (int i = 0; i < 256; i++)
				b2(&o, px[i]);
		}
		dl_feed(d, o.p, o.len);
		for (int i = 0; i < 256; i++)
			CHECK(mem16(d, 0xffff81 + i * 2) == px[i]);
	}
	/* The 8 bit ones too. */
	o.len = 0;
	head(&o, 0x61, 0xffffff, 0);
	b(&o, 0);
	b(&o, 0x99);
	head(&o, 0x60, 0xffffff, 2);
	b(&o, 1);
	b(&o, 2);
	dl_feed(d, o.p, o.len);
	CHECK(d->mem[MEM_MASK] == 1 && d->mem[0] == 2 && d->mem[254] == 0x99 && d->mem[255] != 0x99);
	CHECK(dl_errors(d) == 0);
	free(o.p);
	dl_free(d);
}

static void test_errors(void)
{
	struct dl *d = with_mode(640, 480);
	struct out o = { 0 };
	struct frame f;

	/* The start of a bad command held back, with that of a good one behind it. */
	head(&o, 0x78, 0x0000af, 0x68);
	b(&o, 0);
	b2(&o, 0);
	b(&o, 1);
	b2(&o, 0x7777);
	for (size_t i = 0; i < o.len; i += 5)
		dl_feed(d, o.p + i, o.len - i < 5 ? o.len - i : 5);
	CHECK(dl_errors(d) == 1 && dl_picture(d, &f) && px_at(&f, 0, 0) == 0x7777);
	d->errors = 0;
	o.len = 0;

	/* Zeros are padding. */
	for (int i = 0; i < 5; i++)
		b(&o, 0);
	dl_feed(d, o.p, o.len);
	CHECK(dl_errors(d) == 0);

	/* Junk counts once however long, and so does a command nobody knows. */
	o.len = 0;
	for (int i = 0; i < 50; i++)
		b(&o, 0x55);
	head(&o, 0x68, 0, 1);
	b2(&o, 0x1111);
	b(&o, 0xaf);
	b(&o, 0x99);
	b(&o, 0x12);
	b(&o, 0x13);
	head(&o, 0x68, 2, 1);
	b2(&o, 0x2222);
	dl_feed(d, o.p, o.len);
	CHECK(dl_errors(d) == 2);
	CHECK(dl_picture(d, &f) && px_at(&f, 0, 0) == 0x1111 && px_at(&f, 1, 0) == 0x2222);

	/* Runs that add up to more than the total: cut there. */
	o.len = 0;
	head(&o, 0x69, 1280, 3);
	b(&o, 0);
	b2(&o, 0x3333);
	head(&o, 0x6b, 2560, 3);
	b(&o, 1);
	b2(&o, 0x4444);
	b(&o, 255);
	dl_feed(d, o.p, o.len);
	CHECK(dl_errors(d) == 4 && dl_picture(d, &f) && rect_is(&f, 0, 1, 3, 2));
	CHECK(px_at(&f, 2, 1) == 0x3333 && px_at(&f, 3, 1) == 0);
	CHECK(px_at(&f, 2, 2) == 0x4444 && px_at(&f, 3, 2) == 0);

	/* A table that jumps out of itself is refused and the old one kept. */
	o.len = 0;
	load_table(&o);
	table_head(&o, 16);
	for (int i = 0; i < 16; i++)
		table_entry(&o, 0, 0, 0, i == 9 ? 16 : 0);
	packed(&o, (uint16_t[]){ 0x5a5a }, 1, 1280 * 3, 16);
	dl_feed(d, o.p, o.len);
	CHECK(dl_errors(d) == 5 && dl_picture(d, &f) && px_at(&f, 0, 3) == 0x5a5a);
	/* A wrong header or length. */
	o.len = 0;
	table_head(&o, 15);
	table_head(&o, 4097);
	dl_feed(d, o.p, o.len);
	b(&o, 0);
	dl_feed(d, o.p + o.len - 1, 1);
	CHECK(dl_errors(d) == 7);

	/* A table with a loop that never finishes a pixel: given up on in the end. */
	o.len = 0;
	table_head(&o, 16);
	for (int i = 0; i < 16; i++)
		table_entry(&o, 1, 8, 1, 8);
	head(&o, 0x78, 0, 1);
	for (int i = 0; i < 3000; i++)
		b(&o, 1);
	head(&o, 0x68, 1280 * 4, 1);
	b2(&o, 0x6666);
	dl_feed(d, o.p, o.len);
	CHECK(dl_errors(d) == 8 && dl_picture(d, &f) && rect_is(&f, 0, 4, 1, 1));
	CHECK(px_at(&f, 0, 4) == 0x6666);

	/* The biggest table there can be, one byte at a time. */
	o.len = 0;
	table_head(&o, 4096);
	for (int i = 0; i < 4096; i++)
		table_entry(&o, i, 0, i, 511);
	for (size_t i = 0; i < o.len; i++)
		dl_feed(d, o.p + i, 1);
	CHECK(dl_errors(d) == 8 && d->table[511][1].color == 511 && !d->held_len);
	free(o.p);
	dl_free(d);
}

/* Compare two that were given the same bytes in different pieces. */
static bool same_result(struct dl *a, struct dl *c, bool all_memory)
{
	const struct mode *m = &a->mode;

	if (memcmp(a->ram, c->ram, sizeof(a->ram)) || a->errors != c->errors ||
	    a->lost != c->lost || a->held_len != c->held_len ||
	    memcmp(a->held, c->held, a->held_len) || a->mode.state != c->mode.state ||
	    a->x1 != c->x1 || a->x2 != c->x2 || a->y1 != c->y1 || a->y2 != c->y2 ||
	    a->have_table != c->have_table || memcmp(a->table, c->table, sizeof(a->table)))
		return false;
	if (all_memory)
		return !memcmp(a->mem, c->mem, MEM_SIZE);
	if (m->state == DL_ON &&
	    memcmp(a->mem + m->base, c->mem + m->base, m->stride * (m->h - 1) + m->w * 2))
		return false;
	return !memcmp(a->mem, c->mem, 65536) &&
	       !memcmp(a->mem + MEM_SIZE - 65536, c->mem + MEM_SIZE - 65536, 65536);
}

/* One of each command, cut in two at every byte, then fed in small pieces. */
static void test_split(void)
{
	struct dl *whole = must(dl_new()), *cut = must(dl_new());
	struct out o = { 0 };
	uint16_t px[256];

	for (int i = 0; i < 256; i++)
		px[i] = rnd(3) ? rnd(65536) : 0x1234;
	mode_set(&o, 64, 48);
	load_table(&o);
	linux_row(&o, px, 256, 100);
	packed(&o, px, 200, 1000, 16);
	packed(&o, px, 50, 0x100000, 8);
	head(&o, 0x68, 2000, 20);
	for (int i = 0; i < 20; i++)
		b2(&o, px[i]);
	head(&o, 0x60, 0x100100, 9);
	for (int i = 0; i < 9; i++)
		b(&o, px[i]);
	for (int op = 0x61; op <= 0x69; op += 8) {
		head(&o, op, 3000, 20);
		for (int i = 0; i < 4; i++) {
			b(&o, 5);
			b(&o, i);
			if (op == 0x69)
				b(&o, 7);
		}
	}
	head(&o, 0x63, 0x100200, 5);
	b(&o, 2);
	b(&o, 1);
	b(&o, 2);
	b(&o, 1);
	b(&o, 2);
	b(&o, 3);
	b(&o, 4);
	for (int op = 0x62; op <= 0x6a; op += 8) {
		head(&o, op, 4000, 30);
		b(&o, 0);
		b2(&o, 100);
	}
	b(&o, 0x31);		/* junk, padding, an unknown one */
	b(&o, 0xaf);
	b(&o, 0xaf);
	b(&o, 0xa0);
	b(&o, 0);
	b(&o, 0);
	b(&o, 0xaf);
	b(&o, 0x01);
	b(&o, 0x02);
	head(&o, 0x68, 5000, 1);
	b2(&o, 0xabcd);

	dl_feed(whole, o.p, o.len);
	CHECK(dl_state(whole) == DL_ON && dl_errors(whole) == 2);
	for (size_t at = 0; at <= o.len; at++) {
		cut->errors = 0;
		dl_reset(cut);
		dl_feed(cut, o.p, at);
		dl_feed(cut, o.p + at, o.len - at);
		CHECK(same_result(whole, cut, false));
	}
	for (int step = 1; step < 40; step++) {
		cut->errors = 0;
		dl_reset(cut);
		for (size_t at = 0; at < o.len; at += step)
			dl_feed(cut, o.p + at, o.len - at < (size_t)step ? o.len - at : (size_t)step);
		CHECK(same_result(whole, cut, step == 1));
	}
	free(o.p);
	dl_free(whole);
	dl_free(cut);
}

/* What Linux sends for a whole random picture, then for small changes to it. */
static void test_linux(void)
{
	static const int sizes[][2] = { { 1280, 720 }, { 1920, 1080 }, { 640, 480 }, { 1366, 768 } };

	for (int k = 0; k < 4; k++) {
		int w = sizes[k][0], h = sizes[k][1];
		struct dl *d = with_mode(w, h);
		uint16_t *px = random_picture(w, h);
		struct out o = { 0 };
		struct frame f;

		linux_rect(&o, px, w, 0, 0, w, h);
		/* Each transfer in the 16 KB pieces we would read. */
		for (size_t at = 0; at < o.len; at += 16384)
			dl_feed(d, o.p + at, o.len - at < 16384 ? o.len - at : 16384);
		CHECK(dl_picture(d, &f) && rect_is(&f, 0, 0, w, h) && same_picture(&f, px));
		for (int i = 0; i < 20; i++) {
			int x1 = rnd(w), y1 = rnd(h), x2 = x1 + 1 + rnd(w - x1), y2 = y1 + 1 + rnd(h - y1);

			for (int j = 0; j < 50; j++)
				px[(y1 + rnd(y2 - y1)) * w + x1 + rnd(x2 - x1)] = rnd(65536);
			o.len = 0;
			linux_rect(&o, px, w, x1, y1, x2, y2);
			dl_feed(d, o.p, o.len);
			CHECK(dl_picture(d, &f) && rect_is(&f, x1, y1, x2 - x1, y2 - y1));
		}
		CHECK(same_picture(&f, px));

		/* The same through the compressed command. */
		o.len = 0;
		for (int i = 0; i < w * h; i++)
			px[i] ^= 0x0841;
		load_table(&o);
		for (int i = 0; i < w * h; i += 256)
			packed(&o, px + i, w * h - i < 256 ? w * h - i : 256, i * 2, 16);
		dl_feed(d, o.p, o.len);
		CHECK(dl_picture(d, &f) && same_picture(&f, px));
		CHECK(dl_errors(d) == 0);
		free(px);
		free(o.p);
		dl_free(d);
	}
}

/* Random tables against following them bit by bit. */
static void test_tables(void)
{
	struct dl *d = with_mode(640, 480);
	struct out o = { 0 };

	for (int round = 0; round < 60; round++) {
		int n = 16 + rnd(round % 2 ? 497 : 30), total, bits, start, state, done = 0;
		uint16_t color[512][2], jump[512][2], want[256], sum = 0;
		size_t at;

		o.len = 0;
		table_head(&o, n);
		for (int i = 0; i < n; i++) {
			for (int j = 0; j < 2; j++) {
				color[i][j] = rnd(65536);
				jump[i][j] = rnd(3) ? rnd(n) : 0;
			}
			table_entry(&o, color[i][0], jump[i][0], color[i][1], jump[i][1]);
		}
		total = 1 + rnd(256);
		bits = rnd(2) ? 16 : 8;
		start = state = bits == 16 ? 8 : 0;
		head(&o, bits == 16 ? 0x78 : 0x70, 0, total);
		at = o.len;
		while (done < total && o.len - at < PACKED_MAX) {
			int v = rnd(256);

			b(&o, v);
			for (int i = 0; i < 8 && done < total; i++) {
				sum += color[state][v >> i & 1];
				state = jump[state][v >> i & 1];
				if (!state) {
					want[done++] = sum;
					state = start;
				}
			}
		}
		if (done < total)
			continue;	/* went round in circles */
		dl_feed(d, o.p, o.len);
		CHECK(!d->held_len);
		for (int i = 0; i < total; i++)
			CHECK(bits == 16 ? mem16(d, i * 2) == want[i] : d->mem[i] == (uint8_t)want[i]);
	}
	CHECK(dl_errors(d) == 0);
	free(o.p);
	dl_free(d);
}

static long resident(void)
{
	FILE *f = fopen("/proc/self/statm", "r");
	long all, pages = 0;

	if (!f)
		return 0;
	if (fscanf(f, "%ld %ld", &all, &pages) != 2)
		pages = 0;
	fclose(f);
	return pages * sysconf(_SC_PAGESIZE);
}

/* Memory that nobody wrote to shouldn't cost anything. */
static void test_memory(void)
{
	long before = resident();
	struct dl *d = must(dl_new());

	CHECK(resident() - before < 1 << 20);
	dl_free(d);
	dl_free(NULL);
}

/* Fuzzing */

/* Mostly in the small picture or at the ends of memory. */
static uint32_t fuzz_addr(void)
{
	switch (rnd(8)) {
	case 0: return rnd(1 << 24);
	case 1: return (MEM_SIZE - 600 + rnd(1200)) & MEM_MASK;
	default: return rnd(20000);
	}
}

static void fuzz_command(struct out *o)
{
	static const uint8_t ops[] = { 0x60, 0x61, 0x62, 0x63, 0x68, 0x69, 0x6a, 0x6b, 0x70, 0x78 };
	static const uint8_t regs[] = { 0, 0x0f, 0x10, 0x17, 0x18, 0x1f, 0x20, 0x21, 0x22, 0x23,
					0x24, 0x25, 0xff };
	uint16_t px[256];
	int n = rnd(4) ? 1 + rnd(30) : rnd(256), left = n ? n : 256;
	uint8_t op = ops[rnd(sizeof(ops))];

	switch (rnd(40)) {
	case 0:
		mode_set(o, 1 + rnd(100), 1 + rnd(60));
		return;
	case 1:
		reg(o, regs[rnd(sizeof(regs))], rnd(256));
		return;
	case 2:
		load_table(o);
		return;
	case 3: {
		int entries = 16 + rnd(200);

		table_head(o, entries);
		for (int i = 0; i < entries; i++)
			table_entry(o, rnd(65536), rnd(3) ? rnd(entries) : 0, rnd(65536),
				    rnd(3) ? rnd(entries) : 0);
		return;
	}
	case 4:
		for (int i = rnd(20); i; i--)
			b(o, rnd(4) ? rnd(256) : 0xaf);
		return;
	case 5:
		reg3(o, 0x20, rnd(2) ? rnd(40000) : fuzz_addr());
		return;
	case 6:
		set_blank(o, rnd(3) ? 0 : 1);
		return;
	}
	if (op == 0x70 || op == 0x78) {
		for (int i = 0; i < left; i++)
			px[i] = i && rnd(2) ? px[i - 1] : rnd(65536);
		packed(o, px, left, fuzz_addr(), op == 0x78 ? 16 : 8);
		return;
	}
	head(o, op, fuzz_addr(), n);
	switch (op & 3) {
	case 0:
		for (int i = 0; i < (op & 8 ? left * 2 : left); i++)
			b(o, rnd(256));
		return;
	case 2:
		n = fuzz_addr();
		b(o, n >> 16);
		b2(o, n);
		return;
	}
	while (left > 0) {
		int run = 1 + rnd(left), again;

		b(o, run);
		for (int i = 0; i < ((op & 3) == 1 ? 1 : run) * (op & 8 ? 2 : 1); i++)
			b(o, rnd(256));
		left -= run;
		if ((op & 3) == 3 && left > 0) {
			again = rnd(left + 1);
			b(o, again);
			left -= again;
		}
	}
}

/*
 * The same bytes whole and in pieces must end the same, and every pixel that
 * differs from the last picture must be inside the changed rectangle.
 */
static void fuzz(int rounds, uint32_t seed)
{
	struct dl *a = must(dl_new()), *c = must(dl_new());
	struct out o = { 0 };
	uint8_t *seen = must(malloc(DL_MAX_W * DL_MAX_H * 2)), reply[DL_REPLY_MAX];
	int seen_w = 0, seen_h = 0;

	rng_state = seed ? seed : 1;
	for (int round = 0; round < rounds; round++) {
		struct frame f = { 0 };
		size_t at;
		bool got;

		if (!rnd(100)) {
			dl_reset(a);
			dl_reset(c);
			seen_w = seen_h = 0;
		}
		o.len = 0;
		if (!rnd(20))
			mode_set(&o, 1 + rnd(100), 1 + rnd(60));
		for (int i = 1 + rnd(12); i; i--)
			fuzz_command(&o);
		if (rnd(2)) {	/* damage it */
			for (int i = 1 + rnd(4); i; i--) {
				at = rnd(o.len);
				switch (rnd(3)) {
				case 0:
					o.p[at] = rnd(256);
					break;
				case 1:
					o.p[at] ^= 1 << rnd(8);
					break;
				default:	/* lose a piece */
					{
						size_t cut = rnd(o.len - at < 40 ? o.len - at : 40);

						memmove(o.p + at, o.p + at + cut, o.len - at - cut);
						o.len -= cut;
					}
				}
			}
		}
		/* In a block of its own size, so that reading past it is seen. */
		uint8_t *exact = must(malloc(o.len));

		memcpy(exact, o.p, o.len);
		dl_feed(a, exact, o.len);
		free(exact);
		for (at = 0; at < o.len;) {
			size_t n = rnd(4) ? 1 + rnd(700) : 1 + rnd(8);

			if (n > o.len - at)
				n = o.len - at;
			exact = must(malloc(n));
			memcpy(exact, o.p + at, n);
			dl_feed(c, exact, n);
			free(exact);
			at += n;
		}
		if (!same_result(a, c, round % 1000 == 999)) {
			fprintf(stderr, "seed %u, round %d: cutting it up changed the result\n",
				seed, round);
			exit(1);
		}
		dl_control(a, rnd(256), rnd(32), rnd(65536), rnd(65536), 0, NULL, reply);
		dl_control(a, rnd(2) ? 0xc0 : 0x80, rnd(32), rnd(65536), rnd(2) ? 0xa1 : rnd(65536),
			   rnd(65536), NULL, reply);

		got = dl_picture(a, &f);
		if (got != dl_picture(c, &f))
			abort();
		if (dl_state(a) != DL_ON) {
			seen_w = 0;
			continue;
		}
		if (!got)
			f = (struct frame){ .data = a->mem + a->mode.base, .w = a->mode.w,
					    .h = a->mode.h, .stride = a->mode.stride };
		if (f.w != seen_w || f.h != seen_h)
			seen_w = 0;
		for (int y = 0; y < f.h; y++) {
			const uint8_t *row = f.data + y * f.stride;
			uint8_t *old = seen + y * f.w * 2;

			for (int x = 0; seen_w && x < f.w; x++) {
				const struct rect *r = &f.changed;

				if (old[x * 2] == row[x * 2] && old[x * 2 + 1] == row[x * 2 + 1])
					continue;
				if (x < r->x || x >= r->x + r->w || y < r->y ||
				    y >= r->y + r->h) {
					fprintf(stderr, "seed %u, round %d: missed a change\n", seed, round);
					exit(1);
				}
			}
			memcpy(old, row, f.w * 2);
		}
		seen_w = f.w;
		seen_h = f.h;
	}
	printf("fuzz: %d rounds from seed %u, %lu bad commands skipped\n", rounds, seed, dl_errors(a));
	free(seen);
	free(o.p);
	dl_free(a);
	dl_free(c);
}

/* Speed */

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void bench_one(const char *name, const struct out *o, int w, int h)
{
	struct dl *d = with_mode(w, h);
	struct frame f;
	double start = now(), t;
	int n = 0;

	do {
		for (size_t at = 0; at < o->len; at += 16384)
			dl_feed(d, o->p + at, o->len - at < 16384 ? o->len - at : 16384);
		dl_picture(d, &f);
		n++;
	} while ((t = now() - start) < 1);
	printf("%-28s %8zu bytes a frame %8.0f MB/s in %8.0f frames/s\n", name, o->len,
	       o->len * (double)n / t / 1e6, n / t);
	dl_free(d);
}

static void bench(void)
{
	const int w = 1280, h = 720;
	uint16_t *noise = must(malloc(w * h * 2)), *text = must(malloc(w * h * 2)), v = 0xffff;
	struct out o = { 0 };

	for (int i = 0; i < w * h; i++) {
		noise[i] = rnd(65536);
		if (!rnd(8))	/* short runs, as text has */
			v = rnd(3) ? 0xffff : rnd(65536);
		text[i] = v;
	}
	puts("1280x720, on the machine this runs on:");
	for (int i = 0; i < w * h; i += 256) {
		head(&o, 0x68, i * 2, 0);
		for (int j = 0; j < 256; j++)
			b2(&o, noise[i + j]);
	}
	bench_one("raw", &o, w, h);
	o.len = 0;
	linux_rect(&o, noise, w, 0, 0, w, h);
	bench_one("runs, noise", &o, w, h);
	o.len = 0;
	linux_rect(&o, text, w, 0, 0, w, h);
	bench_one("runs, like text", &o, w, h);
	o.len = 0;
	load_table(&o);
	for (int i = 0; i < w * h; i += 256)
		packed(&o, text + i, 256, i * 2, 16);
	bench_one("compressed, like text", &o, w, h);
	memset(text, 0, w * h * 2);
	o.len = 0;
	linux_rect(&o, text, w, 0, 0, w, h);
	bench_one("runs, one colour", &o, w, h);
	free(o.p);
	free(noise);
	free(text);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "bench")) {
		bench();
		return 0;
	}
	if (argc > 1 && !strcmp(argv[1], "fuzz")) {
		fuzz(argc > 2 ? atoi(argv[2]) : 60000, argc > 3 ? strtoul(argv[3], NULL, 0) : 1);
		return 0;
	}
	test_memory();
	test_control();
	test_mode();
	test_commands();
	test_damage();
	test_wrap();
	test_errors();
	test_split();
	test_tables();
	test_linux();
	printf("dl: %d checks passed\n", checks);
	return 0;
}
