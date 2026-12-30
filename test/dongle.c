/*
 * Test helper for the emulated PC: an HDMI-to-USB adapter, plugged in through
 * Linux's own USB/IP driver (vhci-hcd). To the PC it is a USB Video Class
 * device like the MS2109 sticks, except that its pictures go through a bulk
 * pipe, which is simpler than an isochronous one and just as legal.
 *   dongle jpeg|yuyv
 * Its picture is the file /tmp/dongle-HEIGHT, in the form it is sent. On the
 * FIFO /tmp/dongle: "silent" stops the pictures, "go" starts them again,
 * "spoil" sends one with a wrong byte, "out" pulls the adapter out.
 */
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PAYLOAD 16384
#define LE16(x) (x) & 0xff, (x) >> 8 & 0xff
#define LE32(x) LE16(x), LE16((x) >> 16)

static const uint8_t device[] = {
	18, 1, LE16(0x200), 0xef, 2, 1, 64, LE16(0x534d), LE16(0x2109), LE16(0x2100), 1, 2, 0, 1,
};

/* Sizes in the order of their numbers, and pictures a second, fastest first. */
static const struct size { int w, h, fps[4]; } jpeg[] = {
	{ 1920, 1080, { 30, 10 } }, { 1600, 1200, { 30 } }, { 1280, 720, { 60, 30, 10 } }, { 640, 480, { 60, 30 } },
}, yuyv[] = {
	{ 1920, 1080, { 5 } }, { 800, 600, { 20, 10 } }, { 640, 480, { 30, 20 } },
}, *sizes;
static int nsizes;

static uint8_t config[1024];
static int config_len;

static void add(const uint8_t *d, int n)
{
	memcpy(config + config_len, d, n);
	config_len += n;
}
#define ADD(...) do { uint8_t d[] = { __VA_ARGS__ }; d[0] = sizeof d; add(d, sizeof d); } while (0)

static void make_config(bool is_jpeg)
{
	int start, total;

	ADD(0, 2, 0, 0, 2, 1, 0, 0x80, 250);
	ADD(0, 11, 0, 2, 0x0e, 3, 0, 0);				/* the two interfaces are one thing */
	ADD(0, 4, 0, 0, 0, 0x0e, 1, 0, 0);
	ADD(0, 0x24, 1, LE16(0x100), LE16(13 + 17 + 9), LE32(48000000), 1, 1);
	ADD(0, 0x24, 2, 1, LE16(0x0201), 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0);	/* in: it says "camera" */
	ADD(0, 0x24, 3, 2, LE16(0x0101), 0, 1, 0);		/* out: over USB */
	ADD(0, 4, 1, 0, 1, 0x0e, 2, 0, 0);
	start = config_len;
	ADD(0, 0x24, 1, 1, LE16(0), 0x81, 0, 2, 0, 0, 0, 1, 0);
	if (is_jpeg)
		ADD(0, 0x24, 6, 1, nsizes, 1, 1, 0, 0, 0, 0);
	else
		ADD(0, 0x24, 4, 1, nsizes, 'Y', 'U', 'Y', '2', 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b,
		    0x71, 16, 1, 0, 0, 0, 0);
	for (int i = 0; i < nsizes; i++) {
		int n = 0, size = sizes[i].w * sizes[i].h * 2;

		while (n < 4 && sizes[i].fps[n])
			n++;
		config[config_len] = 26 + 4 * n;
		add((uint8_t[]){ 26 + 4 * n, 0x24, is_jpeg ? 7 : 5, i + 1, 0, LE16(sizes[i].w), LE16(sizes[i].h),
			LE32(1000000), LE32(100000000), LE32(size), LE32(10000000 / sizes[i].fps[0]), n }, 26);
		for (int j = 0; j < n; j++)
			add((uint8_t[]){ LE32(10000000 / sizes[i].fps[j]) }, 4);
	}
	total = config_len - start;
	config[start + 4] = total;
	config[start + 5] = total >> 8;
	ADD(0, 5, 0x81, 2, LE16(512), 0);
	config[2] = config_len;
	config[3] = config_len >> 8;
}

/* --- USB/IP ----------------------------------------------------------------- */

static int bus;

static void whole(bool out, void *p, size_t n)
{
	while (n) {
		ssize_t r = out ? write(bus, p, n) : read(bus, p, n);

		if (r <= 0)
			exit(0);
		p = (char *)p + r;
		n -= r;
	}
}

static void answer(uint32_t seq, int status, const void *data, uint32_t n)
{
	uint32_t h[12] = { htonl(3), seq, 0, 0, 0, htonl(status), htonl(n) };

	whole(true, h, sizeof h);
	if (data)
		whole(true, (void *)data, n);
}

static uint8_t probe[34] = { 0, 0, 1, 1 };	/* format, size and rate agreed on */
static struct { uint32_t seq; int len; } waiting[64];
static int nwaiting;

static void set_le32(uint8_t *p, uint32_t v)
{
	memcpy(p, (uint8_t[]){ LE32(v) }, 4);
}

static uint32_t interval(void)
{
	return probe[4] | probe[5] << 8 | probe[6] << 16 | (uint32_t)probe[7] << 24;
}

static void control(uint32_t seq, const uint8_t *s, uint8_t *data)
{
	int value = s[2] | s[3] << 8, want = s[6] | s[7] << 8, n = 0;
	const void *from = NULL;
	uint8_t text[64];

	if (s[0] == 0x80 && s[1] == 6) {
		if (value >> 8 == 1) {
			from = device;
			n = sizeof device;
		} else if (value >> 8 == 2) {
			from = config;
			n = config_len;
		} else if (value >> 8 == 3) {
			const char *name = "USB Video";

			if (value & 0xff) {
				for (n = 2; *name; n += 2) {
					text[n] = *name++;
					text[n + 1] = 0;
				}
			} else {
				text[2] = 9;
				text[3] = 4;
				n = 4;
			}
			text[0] = n;
			text[1] = 3;
			from = text;
		} else {
			answer(seq, -32, NULL, 0);
			return;
		}
	} else if (s[0] == 0x21 && s[1] == 1 && value >> 8 <= 2) {		/* set: probe or commit */
		int i;

		memcpy(probe, data, want < 26 ? want : 26);
		if (probe[3] < 1 || probe[3] > nsizes)
			probe[3] = 1;
		i = probe[3] - 1;
		if (!interval())
			set_le32(probe + 4, 10000000 / sizes[i].fps[0]);
		set_le32(probe + 18, sizes[i].w * sizes[i].h * 2);
		set_le32(probe + 22, PAYLOAD);
		if (value >> 8 == 2)
			printf("asked for %dx%d at %u\n", sizes[i].w, sizes[i].h, 10000000 / interval());
	} else if (s[0] == 0xa1 && value >> 8 <= 2 && s[4] == 1) {		/* get */
		text[0] = s[1] == 0x85 ? 26 : 3;
		text[1] = 0;
		from = s[1] == 0x85 || s[1] == 0x86 ? text : probe;
		n = s[1] == 0x85 ? 2 : s[1] == 0x86 ? 1 : 26;
	} else if (s[0] & 0x80 && s[0] & 0x60) {
		answer(seq, -32, NULL, 0);
		return;
	} else if (s[0] & 0x80) {
		text[0] = text[1] = 0;
		from = text;
		n = 2;
	}
	if (!(s[0] & 0x80))
		answer(seq, 0, NULL, want);
	else
		answer(seq, 0, from, n < want ? n : want);
}

static void unlink_one(uint32_t seq, uint32_t which)
{
	uint32_t h[12] = { htonl(4), seq };

	for (int i = 0; i < nwaiting; i++)
		if (waiting[i].seq == which) {
			memmove(waiting + i, waiting + i + 1, (--nwaiting - i) * sizeof *waiting);
			h[5] = htonl(-104);
			break;
		}
	whole(true, h, sizeof h);
}

static void urb(void)
{
	uint32_t h[12];
	static uint8_t data[65536];

	whole(false, h, sizeof h);
	if (ntohl(h[0]) == 2) {
		unlink_one(h[1], h[5]);
		return;
	}
	if (!ntohl(h[3]) && ntohl(h[6]) <= sizeof data)
		whole(false, data, ntohl(h[6]));
	if (!ntohl(h[4]))
		control(h[1], (uint8_t *)&h[10], data);
	else if (nwaiting < 64)
		waiting[nwaiting].seq = h[1], waiting[nwaiting++].len = ntohl(h[6]);
}

/* --- pictures --------------------------------------------------------------- */

static uint8_t picture[1920 * 1200 * 2];
static size_t have, sent;
static bool silent, spoil, sending;
static uint8_t toggle;

static int64_t now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

static void next_picture(void)
{
	char path[32];
	int f;

	snprintf(path, sizeof path, "/tmp/dongle-%d", sizes[probe[3] - 1].h);
	f = open(path, O_RDONLY);
	have = 0;
	for (ssize_t n; f >= 0 && (n = read(f, picture + have, sizeof picture - have)) > 0; )
		have += n;
	if (f >= 0)
		close(f);
	if (spoil) {		/* no such marker, which a decoder may not get over */
		picture[2] = 0xff;
		picture[3] = 0xba;
	}
	spoil = false;
	sent = 0;
	sending = have > 0;
}

static void send_some(void)
{
	static uint8_t out[PAYLOAD];
	int room = waiting[0].len < PAYLOAD ? waiting[0].len : PAYLOAD;
	size_t n = have - sent;
	bool last = n <= (size_t)room - 2;

	if (!last)
		n = room - 2;
	out[0] = 2;
	out[1] = 0x80 | toggle | (last ? 2 : 0);
	memcpy(out + 2, picture + sent, n);
	answer(waiting[0].seq, 0, out, n + 2);
	memmove(waiting, waiting + 1, --nwaiting * sizeof *waiting);
	sent += n;
	if (last) {
		sending = false;
		toggle ^= 1;
	}
}

int main(int argc, char **argv)
{
	bool is_jpeg = argc > 1 && !strcmp(argv[1], "jpeg");
	int s[2], f, orders;
	int64_t due = 0;
	char m[64];

	setvbuf(stdout, NULL, _IOLBF, 0);
	sizes = is_jpeg ? jpeg : yuyv;
	nsizes = is_jpeg ? 4 : 3;
	make_config(is_jpeg);
	mkfifo("/tmp/dongle", 0600);
	orders = open("/tmp/dongle", O_RDWR | O_NONBLOCK);
	socketpair(AF_UNIX, SOCK_STREAM, 0, s);
	bus = s[0];
	f = open("/sys/devices/platform/vhci_hcd.0/attach", O_WRONLY);
	snprintf(m, sizeof m, "0 %d 65537 3", s[1]);
	if (f < 0 || write(f, m, strlen(m)) < 0) {
		perror("attach");
		return 1;
	}
	close(f);
	close(s[1]);
	for (;;) {
		struct pollfd p[2] = { { bus, POLLIN, 0 }, { orders, POLLIN, 0 } };
		int64_t t = now_us();
		bool want = nwaiting && !silent;

		if (want && !sending && t >= due) {
			next_picture();
			due = (due < t - 200000 ? t : due) + interval() / 10;
		}
		if (want && sending) {
			send_some();
			if (poll(p, 2, 0) <= 0)
				continue;
		} else {
			poll(p, 2, want ? (due > t ? (due - t) / 1000 + 1 : 1) : -1);
		}
		if (p[1].revents) {
			ssize_t n = read(orders, m, sizeof m - 1);

			m[n > 0 ? n : 0] = 0;
			if (!strncmp(m, "out", 3))
				return 0;
			if (!strncmp(m, "spoil", 5))
				spoil = true;
			else
				silent = !strncmp(m, "silent", 6);
		}
		if (p[0].revents)
			urb();
	}
}
