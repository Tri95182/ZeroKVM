/*
 * DisplayLink (USB 2.0, DL-1x5), the device's side.
 *
 * Ported to C from doominator42's ZeroKVM, which worked out most of the
 * protocol: https://github.com/doominator42/ZeroKVM (displaylink.md,
 * DlDecoder.cs, DlMemory.cs, DlFunctionFs.cs, DlVendorUsbDescriptor.cs).
 *
 * How it is laid out here:
 * - Graphics memory is a private mapping, so only touched pages use memory.
 *   An address past its end wraps, as 24 bits do.
 * - A command does nothing until all of it has arrived, so where the stream
 *   is cut can't change the result. The start of an unfinished one waits
 *   in `held`.
 * - Runs are unpacked into a small buffer with whole 16-byte writes, then
 *   copied out once. That is quicker than exact writes for short runs, and
 *   leaves one place that writes graphics memory and notes what changed.
 * - Pixels are kept little-endian, where the real chip keeps them big-endian.
 *   Only a driver that mixes 8 and 16 bit commands in one place could tell.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "dl.h"
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#define MEM_SIZE (1u << 24)
#define MEM_MASK (MEM_SIZE - 1)

#define CMD 0xaf		/* every command starts with this */
#define HEAD 6			/* CMD, opcode, 3 bytes of address, pixel count */

/* The table command: CMD, opcode, 4 bytes that never change, 2 unused, 2 of length. */
#define TABLE_HEAD 10
#define TABLE_ENTRY 9
#define TABLE_MAX 4096		/* entries */
#define STATES 512		/* a jump has 9 bits, so later entries are out of reach */

/*
 * A compressed command has no length of its own, and a hostile table can
 * make one that never ends. This is four times what the pixels take raw.
 */
#define PACKED_MAX 2048
/* No other command is longer than this. */
#define SHORT_MAX (HEAD + PACKED_MAX)
#define HELD_MAX (TABLE_HEAD + TABLE_MAX * TABLE_ENTRY)

/* A run may overshoot: up to 255 pixels, one more run of 256, a 16-byte write. */
#define RUN_BYTES (511 * 2 + 16)

#define REGS 0xc300		/* where the registers are in the chip's RAM */
enum reg {
	REG_DEPTH = 0x00,
	REG_W = 0x0f,
	REG_H = 0x17,
	REG_BLANK = 0x1f,
	REG_BASE16 = 0x20,
	REG_STRIDE16 = 0x23,
	REG_LATCH = 0xff,
};

/* What one byte of a compressed command does in one state of the table. */
struct lut {
	uint16_t next[STATES][256];	/* the state after it << 4 | pixels it finishes */
	/* Their values. Slots past the last hold what is left over for the next byte. */
	uint16_t px[STATES][256][8];
};

struct mode {
	enum dl_state state;
	uint32_t base, stride;
	int w, h;
};

struct dl {
	uint8_t *mem;
	struct lut *lut8, *lut16;	/* filled in one state at a time, when needed */
	bool lut8_ready[STATES], lut16_ready[STATES];
	struct { uint16_t color, jump; } table[STATES][2];
	bool have_table;

	struct mode mode;
	int x1, y1, x2, y2;	/* what changed; nothing if y2 is 0 */
	uint32_t serial;
	unsigned long errors;
	bool lost;		/* skipping to the next command */

	uint8_t edid[DL_EDID_MAX];
	size_t edid_len;
	uint8_t ram[0x10000];

	size_t held_len;
	uint8_t held[HELD_MAX];
};

#define LUT_BYTES (2 * sizeof(struct lut))

/* Pixels */

typedef uint8_t vec __attribute__((vector_size(16)));

static inline void swap8(uint8_t *dst, const uint8_t *src)
{
#ifdef __ARM_NEON
	vst1q_u8(dst, vrev16q_u8(vld1q_u8(src)));
#else
	uint16_t v[8];

	memcpy(v, src, 16);
	for (int i = 0; i < 8; i++)
		v[i] = v[i] << 8 | v[i] >> 8;
	memcpy(dst, v, 16);
#endif
}

/* Big-endian pixels to little-endian, exactly `len` bytes. */
static inline void swap_copy(uint8_t *restrict dst, const uint8_t *restrict src, uint32_t len)
{
	uint32_t i = 0;

	for (; i + 16 <= len; i += 16)
		swap8(dst + i, src + i);
	for (; i + 2 <= len; i += 2) {
		dst[i] = src[i + 1];
		dst[i + 1] = src[i];
	}
}

/* The next two write up to 15 bytes past `len`. */
static inline void span_copy(uint8_t *restrict dst, const uint8_t *restrict src, uint32_t len,
			     int bpp, bool may_read_past)
{
	if (!may_read_past) {
		if (bpp == 2)
			swap_copy(dst, src, len);
		else
			memcpy(dst, src, len);
		return;
	}
	for (uint32_t i = 0; i < len; i += 16) {
		if (bpp == 2)
			swap8(dst + i, src + i);
		else
			memcpy(dst + i, src + i, 16);
	}
}

static inline void span_fill(uint8_t *dst, const uint8_t *big_endian, uint32_t len, int bpp)
{
	uint8_t a = big_endian[bpp - 1], b = big_endian[0];
	vec v = { a, b, a, b, a, b, a, b, a, b, a, b, a, b, a, b };

	for (uint32_t i = 0; i < len; i += 16)
		memcpy(dst + i, &v, 16);
}

/* What changed */

static void all_changed(struct dl *d)
{
	d->x1 = d->y1 = 0;
	d->x2 = d->mode.w;
	d->y2 = d->mode.h;
}

/* `addr + len` is at most MEM_SIZE, and len isn't 0. */
static inline void changed(struct dl *d, uint32_t addr, uint32_t len)
{
	const struct mode *m = &d->mode;
	uint32_t end = addr + len, first, last, y1, y2;
	int x1, x2;

	if (m->state != DL_ON || end <= m->base)
		return;
	first = addr > m->base ? addr - m->base : 0;
	last = end - m->base - 1;
	y1 = first / m->stride;
	if (y1 >= (uint32_t)m->h)
		return;
	first -= y1 * m->stride;
	last -= y1 * m->stride;
	y2 = y1;
	if (last < m->stride) {
		x1 = first / 2;
		x2 = last / 2 + 1;
		if (x1 >= m->w)
			return;		/* between the rows */
		if (x2 > m->w)
			x2 = m->w;
	} else {
		x1 = 0;
		x2 = m->w;
		y2 += last / m->stride;
		if (y2 >= (uint32_t)m->h)
			y2 = m->h - 1;
	}
	if (!d->y2) {
		d->x1 = x1;
		d->x2 = x2;
		d->y1 = y1;
		d->y2 = y2 + 1;
		return;
	}
	if (x1 < d->x1)
		d->x1 = x1;
	if (x2 > d->x2)
		d->x2 = x2;
	if ((int)y1 < d->y1)
		d->y1 = y1;
	if ((int)y2 >= d->y2)
		d->y2 = y2 + 1;
}

/* Graphics memory: `addr` is below MEM_SIZE and `len` at most 512 bytes. */

static inline void put(struct dl *d, uint32_t addr, const uint8_t *src, uint32_t len)
{
	uint32_t room = MEM_SIZE - addr;

	if (__builtin_expect(len > room, 0)) {
		memcpy(d->mem, src + room, len - room);
		changed(d, 0, len - room);
		len = room;
	}
	memcpy(d->mem + addr, src, len);
	changed(d, addr, len);
}

static inline uint32_t be16(const uint8_t *p)
{
	return p[0] << 8 | p[1];
}

static inline uint32_t be24(const uint8_t *p)
{
	return (uint32_t)p[0] << 16 | p[1] << 8 | p[2];
}

static inline uint32_t count256(uint8_t n)
{
	return n ? n : 256;
}

/* Registers */

/* Work out the mode from the registers. */
static void latch(struct dl *d)
{
	const uint8_t *r = d->ram + REGS;
	struct mode m = {
		.w = be16(r + REG_W), .h = be16(r + REG_H),
		.base = be24(r + REG_BASE16), .stride = be24(r + REG_STRIDE16),
	};
	uint8_t depth = r[REG_DEPTH];

	if (!m.stride)
		m.stride = m.w * 2;
	if (!m.w || !m.h)
		m.state = DL_NO_MODE;
	else if (r[REG_BLANK])
		m.state = DL_BLANK;
	/*
	 * 1 is 24 bits: 565 here as ever, and the bits it drops in another
	 * place that we don't show. 8 and 9 are the same two on other chips.
	 */
	else if (depth != 0 && depth != 1 && depth != 8 && depth != 9)
		m.state = DL_BAD_MODE;
	else if (m.w > DL_MAX_W || m.h > DL_MAX_H)
		m.state = DL_BAD_MODE;
	/* Rows that overlap or start in the middle of a pixel. */
	else if (m.stride < (uint32_t)m.w * 2 || (m.stride | m.base) & 1)
		m.state = DL_BAD_MODE;
	/* A picture is read in place, so it can't run past the end of memory. */
	else if (m.base + (uint64_t)m.stride * (m.h - 1) + m.w * 2 > MEM_SIZE)
		m.state = DL_BAD_MODE;
	else
		m.state = DL_ON;

	if (m.state == d->mode.state && m.base == d->mode.base && m.stride == d->mode.stride &&
	    m.w == d->mode.w && m.h == d->mode.h)
		return;
	d->mode = m;
	d->y2 = 0;
	if (m.state == DL_ON)
		all_changed(d);
}

/*
 * A driver writes 0 to the last register, then the others, then 0xff to the
 * last to have them used at once. While that one isn't 0, each write counts.
 */
static void set_register(struct dl *d, uint8_t reg, uint8_t value)
{
	d->ram[REGS + reg] = value;
	if (d->ram[REGS + REG_LATCH])
		latch(d);
}

/*
 * The commands. Each gets one from its first byte (CMD) with at least HEAD
 * bytes there, and returns its length, 0 if there is more to come, or -1 if
 * it is no good.
 */

static int cmd_raw(struct dl *d, const uint8_t *s, size_t len, int bpp)
{
	uint32_t n = count256(s[5]) * bpp, addr = be24(s + 2);

	if (len < HEAD + n)
		return 0;
	if (bpp == 2 && n <= MEM_SIZE - addr) {
		swap_copy(d->mem + addr, s + HEAD, n);
		changed(d, addr, n);
	} else if (bpp == 2) {
		uint8_t px[512];

		swap_copy(px, s + HEAD, n);
		put(d, addr, px, n);
	} else {
		put(d, addr, s + HEAD, n);
	}
	return HEAD + n;
}

/* One value and a count, repeated. */
static int cmd_fill(struct dl *d, const uint8_t *s, size_t len, int bpp)
{
	const uint8_t *p = s + HEAD, *end = s + len;
	uint32_t total = count256(s[5]), done = 0;
	uint8_t px[RUN_BYTES];

	do {
		uint32_t n;

		if (end - p < 1 + bpp)
			return 0;
		n = count256(*p++);
		span_fill(px + done * bpp, p, n * bpp, bpp);
		p += bpp;
		done += n;
	} while (done < total);
	if (done > total)
		d->errors++;
	put(d, be24(s + 2), px, total * bpp);
	return p - s;
}

/* Some pixels as they are, then how often to repeat the last; again. */
static int cmd_runs(struct dl *d, const uint8_t *s, size_t len, int bpp)
{
	const uint8_t *p = s + HEAD, *end = s + len;
	uint32_t total = count256(s[5]), done = 0;
	uint8_t px[RUN_BYTES];

	for (;;) {
		uint32_t n;

		if (p == end)
			return 0;
		n = count256(*p++);
		if ((size_t)(end - p) < n * bpp)
			return 0;
		span_copy(px + done * bpp, p, n * bpp, bpp, (size_t)(end - p) >= n * bpp + 16);
		p += n * bpp;
		done += n;
		if (done >= total)
			break;		/* no repeat count after the last */
		if (p == end)
			return 0;
		n = *p++;
		span_fill(px + done * bpp, p - 1 - bpp, n * bpp, bpp);
		done += n;
		if (done >= total)
			break;
	}
	if (done > total)
		d->errors++;
	put(d, be24(s + 2), px, total * bpp);
	return p - s;
}

static int cmd_copy(struct dl *d, const uint8_t *s, size_t len, int bpp)
{
	uint32_t n = count256(s[5]) * bpp, to = be24(s + 2), from, room;
	uint8_t px[512];

	if (len < HEAD + 3)
		return 0;
	from = be24(s + HEAD);
	/* Linux copies a pixel onto itself after a mode change; nothing changes. */
	if (from == to)
		return HEAD + 3;
	room = MEM_SIZE - from;
	if (n > room) {
		memcpy(px, d->mem + from, room);
		memcpy(px + room, d->mem, n - room);
	} else {
		memcpy(px, d->mem + from, n);
	}
	put(d, to, px, n);
	return HEAD + 3;
}

/* Follow the table for all 256 bytes that can come in one state. */
static __attribute__((noinline)) void fill_lut(struct dl *d, struct lut *l, uint32_t state,
					       uint32_t start)
{
	for (int byte = 0; byte < 256; byte++) {
		uint16_t *px = l->px[state][byte], color = 0;
		uint32_t s = state;
		int n = 0;

		for (int bit = 0; bit < 8; bit++) {
			int b = byte >> bit & 1;

			color += d->table[s][b].color;
			s = d->table[s][b].jump;
			if (!s) {	/* a pixel is complete */
				px[n++] = color;
				s = start;
			}
		}
		l->next[state][byte] = s << 4 | n;
		while (n < 8)
			px[n++] = color;
	}
}

/*
 * Bits that walk through the table. Each step adds to the colour, and each
 * finished pixel is the one before it plus that.
 */
static int cmd_packed(struct dl *d, const uint8_t *s, size_t len, int bpp)
{
	struct lut *l = bpp == 2 ? d->lut16 : d->lut8;
	bool *ready = bpp == 2 ? d->lut16_ready : d->lut8_ready;
	uint32_t start = bpp == 2 ? 8 : 0, state = start;
	uint32_t total = count256(s[5]), done = 0;
	const uint8_t *p = s + HEAD, *end = s + len, *limit = p + PACKED_MAX;
	uint16_t px[256 + 8], color = 0;

	if (!d->have_table)
		return -1;
	if (len > SHORT_MAX)
		end = limit;
	do {
		const uint16_t *add;
		uint32_t next;

		if (p == end)
			return p == limit ? -1 : 0;
		if (__builtin_expect(!ready[state], 0)) {
			fill_lut(d, l, state, start);
			ready[state] = true;
		}
		add = l->px[state][*p];
		next = l->next[state][*p++];
#ifdef __ARM_NEON
		vst1q_u16(px + done, vaddq_u16(vld1q_u16(add), vdupq_n_u16(color)));
		color += add[7];
#else
		for (int i = 0; i < 8; i++)
			px[done + i] = add[i] + color;
		color += add[7];
#endif
		done += next & 15;
		state = next >> 4;
	} while (done < total);

	if (bpp == 1) {
		uint8_t px8[256];

		for (uint32_t i = 0; i < total; i++)
			px8[i] = px[i];
		put(d, be24(s + 2), px8, total);
	} else {
		put(d, be24(s + 2), (const uint8_t *)px, total * 2);
	}
	return p - s;
}

static int cmd_table(struct dl *d, const uint8_t *s, size_t len)
{
	static const uint8_t magic[4] = { 0x26, 0x38, 0x71, 0xcd };
	uint32_t n, size;
	const uint8_t *e;

	if (len < TABLE_HEAD)
		return 0;
	n = be16(s + 8);
	if (memcmp(s + 2, magic, 4) || n < 16 || n > TABLE_MAX)
		return -1;
	size = TABLE_HEAD + n * TABLE_ENTRY;
	if (len < size)
		return 0;

	/* Look before touching the one we have. */
	for (e = s + TABLE_HEAD; e < s + size; e += TABLE_ENTRY) {
		if (((e[3] & 31) << 4 | e[4] >> 4) >= (int)n || ((e[8] & 31) << 4 | (e[4] & 15)) >= (int)n) {
			d->errors++;
			return size;
		}
	}
	memset(d->table, 0, sizeof(d->table));
	e = s + TABLE_HEAD;
	for (uint32_t i = 0; i < n && i < STATES; i++, e += TABLE_ENTRY) {
		d->table[i][0].color = be16(e);
		d->table[i][0].jump = (e[3] & 31) << 4 | e[4] >> 4;
		d->table[i][1].color = be16(e + 5);
		d->table[i][1].jump = (e[8] & 31) << 4 | (e[4] & 15);
	}
	memset(d->lut8_ready, 0, sizeof(d->lut8_ready));
	memset(d->lut16_ready, 0, sizeof(d->lut16_ready));
	d->have_table = true;
	return size;
}

/* As many whole commands as there are. Returns how many bytes those took. */
static size_t run(struct dl *d, const uint8_t *s, size_t len)
{
	size_t at = 0;

	while (at < len) {
		const uint8_t *c = s + at;
		size_t left = len - at;
		int n;

		if (c[0] != CMD) {
			/* Zeros are padding. Anything else: look for the next command. */
			const uint8_t *next = memchr(c, CMD, left);
			size_t skip = next ? (size_t)(next - c) : left;

			for (size_t i = 0; i < skip && !d->lost; i++) {
				if (c[i]) {
					d->errors++;
					d->lost = true;
				}
			}
			at += skip;
			continue;
		}
		if (left < 2)
			break;
		if (c[1] == CMD) {	/* padding too, and the second may start a command */
			at++;
			continue;
		}
		if (c[1] == 0xa0) {	/* flush: we never keep anything back */
			d->lost = false;
			at += 2;
			continue;
		}
		if (c[1] == 0x20) {
			if (left < 4)
				break;
			set_register(d, c[2], c[3]);
			d->lost = false;
			at += 4;
			continue;
		}
		switch (c[1]) {
		case 0x60: case 0x61: case 0x62: case 0x63:
		case 0x68: case 0x69: case 0x6a: case 0x6b:
		case 0x70: case 0x78: case 0xe0:
			if (left < HEAD)
				return at;
		}
		switch (c[1]) {
		case 0x6b: n = cmd_runs(d, c, left, 2); break;
		case 0x78: n = cmd_packed(d, c, left, 2); break;
		case 0x68: n = cmd_raw(d, c, left, 2); break;
		case 0x69: n = cmd_fill(d, c, left, 2); break;
		case 0x6a: n = cmd_copy(d, c, left, 2); break;
		case 0x63: n = cmd_runs(d, c, left, 1); break;
		case 0x70: n = cmd_packed(d, c, left, 1); break;
		case 0x60: n = cmd_raw(d, c, left, 1); break;
		case 0x61: n = cmd_fill(d, c, left, 1); break;
		case 0x62: n = cmd_copy(d, c, left, 1); break;
		case 0xe0: n = cmd_table(d, c, left); break;
		default: n = -1;
		}
		if (!n)
			break;
		d->lost = n < 0;
		if (n < 0) {
			d->errors++;
			n = 2;
		}
		at += n;
	}
	return at;
}

void dl_feed(struct dl *d, const uint8_t *data, size_t len)
{
	/* Finish what the last call left, with a little of this one at a time. */
	while (d->held_len) {
		size_t old = d->held_len, take = sizeof(d->held) - old, used;

		if (!len)
			return;
		if (take > SHORT_MAX)
			take = SHORT_MAX;
		if (take > len)
			take = len;
		memcpy(d->held + old, data, take);
		used = run(d, d->held, old + take);
		if (used >= old) {
			d->held_len = 0;
			data += used - old;
			len -= used - old;
		} else if (used) {
			d->held_len = old - used;
			memmove(d->held, d->held + used, d->held_len);
		} else {
			/* `held` has room for the longest command, so it never fills up. */
			d->held_len = old + take;
			data += take;
			len -= take;
		}
	}
	if (len) {
		size_t used = run(d, data, len);

		d->held_len = len - used;
		memcpy(d->held, data + used, d->held_len);
	}
}

/* Control requests */

/* What we are, for a driver that asks: how big a mode we take. */
static const uint8_t vendor_desc[] = {
	26, 0x5f, 1, 0, 24,
	0x00, 0x02, 4, (DL_MAX_W * DL_MAX_H) & 255, (DL_MAX_W * DL_MAX_H) >> 8 & 255,
		       (DL_MAX_W * DL_MAX_H) >> 16, 0,
	0x01, 0x02, 4, DL_MAX_W & 255, DL_MAX_W >> 8, 0, 0,
	0x02, 0x02, 4, DL_MAX_H & 255, DL_MAX_H >> 8, 0, 0,
};

/* A 12-bit CRC of the descriptor after its first two bytes. */
static uint32_t vendor_desc_sum(void)
{
	uint32_t crc = 0;

	for (size_t i = 2; i < sizeof(vendor_desc); i++) {
		crc ^= vendor_desc[i];
		for (int bit = 0; bit < 8; bit++)
			crc = crc >> 1 ^ (crc & 1 ? 0x80f : 0);
	}
	return crc;
}

static int reply_le32(uint8_t *reply, uint16_t length, uint32_t v)
{
	uint8_t b[4] = { v, v >> 8, v >> 16, v >> 24 };
	int n = length < 4 ? length : 4;

	memcpy(reply, b, n);
	return n;
}

/* A status byte, 0 if all is well, then the bytes asked for. */
static int read_edid(const struct dl *d, uint16_t value, uint16_t length, uint8_t *reply)
{
	uint32_t offset = value >> 8 | (value & 255) << 8;

	if (!length)
		return 0;
	memset(reply, 0, length);
	if (offset >= d->edid_len || length - 1u > d->edid_len - offset)
		reply[0] = 1;
	else
		memcpy(reply + 1, d->edid + offset, length - 1);
	return length;
}

static int control_in(struct dl *d, uint8_t request, uint16_t value, uint16_t index,
		      uint16_t length, uint8_t *reply)
{
	switch (request) {
	case 0x02:
		if (index != 0xa1 && index != 0x10a1)
			return -1;
		return read_edid(d, value, length, reply);
	case 0x04:
		memset(reply, 0, length);
		if ((size_t)index + length <= sizeof(d->ram))
			memcpy(reply, d->ram + index, length);
		return length;
	case 0x05:
		return reply_le32(reply, length, vendor_desc_sum());
	case 0x06:
		/*
		 * A stand-alone ASIC, without protocol errors. Bit 0 would send
		 * the driver to descriptor 0x5f, and only a patched kernel lets
		 * us answer that.
		 */
		return reply_le32(reply, length, 0xf0005000);
	case 0x08: case 0x13:
		return 0;	/* unknown, and drivers are happy with an empty reply */
	}
	return -1;
}

static int control_out(struct dl *d, uint8_t request, uint16_t index, uint16_t length,
		       const uint8_t *data)
{
	switch (request) {
	case 0x03:
		if (!length || !data || (size_t)index + length > sizeof(d->ram))
			return 0;
		memcpy(d->ram + index, data, length);
		if (index + length > REGS && index < REGS + 256 && d->ram[REGS + REG_LATCH])
			latch(d);
		return 0;
	/* The key for the stream. Every driver known sends one that means "none". */
	case 0x12:
	/* Unknown, but drivers send these and expect them to work. */
	case 0x07: case 0x0e: case 0x10: case 0x11: case 0x14: case 0x15:
		return 0;
	}
	return -1;
}

int dl_control(struct dl *d, uint8_t request_type, uint8_t request, uint16_t value,
	       uint16_t index, uint16_t length, const uint8_t *data, uint8_t *reply)
{
	if (request_type == 0x40)
		return control_out(d, request, index, length, data);
	if (length > DL_REPLY_MAX)
		length = DL_REPLY_MAX;
	if (request_type == 0xc0)
		return control_in(d, request, value, index, length, reply);
	/* GET_DESCRIPTOR for 0x5f. */
	if (request_type == 0x80 && request == 6 && value == 0x5f00) {
		if (length > sizeof(vendor_desc))
			length = sizeof(vendor_desc);
		memcpy(reply, vendor_desc, length);
		return length;
	}
	return -1;
}

/* The rest */

struct dl *dl_new(void)
{
	struct dl *d = calloc(1, sizeof(*d));

	if (!d)
		return NULL;
	d->mem = mmap(NULL, MEM_SIZE + LUT_BYTES, PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (d->mem == MAP_FAILED) {
		free(d);
		return NULL;
	}
	d->lut8 = (struct lut *)(d->mem + MEM_SIZE);
	d->lut16 = d->lut8 + 1;
	/* Touched here and there, so 2 MB pages would only waste memory. */
	madvise(d->lut8, LUT_BYTES, MADV_NOHUGEPAGE);
	return d;
}

void dl_free(struct dl *d)
{
	if (!d)
		return;
	munmap(d->mem, MEM_SIZE + LUT_BYTES);
	free(d);
}

void dl_reset(struct dl *d)
{
	/* Gives the memory back; it reads as zeros afterwards. */
	madvise(d->mem, MEM_SIZE + LUT_BYTES, MADV_DONTNEED);
	memset(d->ram, 0, sizeof(d->ram));
	memset(d->lut8_ready, 0, sizeof(d->lut8_ready));
	memset(d->lut16_ready, 0, sizeof(d->lut16_ready));
	d->mode = (struct mode){ 0 };
	d->have_table = d->lost = false;
	d->held_len = 0;
	d->y2 = 0;
}

void dl_set_edid(struct dl *d, const uint8_t *edid, size_t len)
{
	if (len > sizeof(d->edid))
		len = sizeof(d->edid);
	if (len)
		memcpy(d->edid, edid, len);
	d->edid_len = len;
}

enum dl_state dl_state(const struct dl *d)
{
	return d->mode.state;
}

bool dl_picture(struct dl *d, struct frame *out)
{
	const struct mode *m = &d->mode;

	if (m->state != DL_ON || !d->y2)
		return false;
	*out = (struct frame){
		.data = d->mem + m->base,
		.format = PIX_RGB565,
		.w = m->w, .h = m->h, .stride = m->stride,
		.full_range = true,
		.changed = { d->x1, d->y1, d->x2 - d->x1, d->y2 - d->y1 },
		.serial = ++d->serial,
	};
	d->y2 = 0;
	return true;
}

unsigned long dl_errors(const struct dl *d)
{
	return d->errors;
}
