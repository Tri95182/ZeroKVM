#include "capture.h"
#include "edid.h"
#include "font.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SEARCH_MS 3000		/* between looks for the adapter */
#define SIGNAL_MS 700		/* between looks for a signal */
#define STALL_MS 1200		/* no frame for this long: look at the signal again */
#define MAX_RESTARTS 3

int64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do
		r = ioctl(fd, req, arg);
	while (r < 0 && errno == EINTR);
	return r;
}

static bool set_state(struct capture *c, enum cap_state s)
{
	bool changed = c->state != s;

	c->state = s;
	return changed;
}

static bool fail(struct capture *c, const char *what)
{
	snprintf(c->error, sizeof c->error, "%s: %s", what, strerror(errno));
	fprintf(stderr, "zerokvm: %s\n", c->error);
	return set_state(c, CAP_FAILED);
}

/* --- finding the adapter ------------------------------------------------- */

static int open_hdmi_node(const char *path, bool *unicam)
{
	struct v4l2_capability cap = { 0 };
	int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0)
		return -1;
	if (xioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
		uint32_t caps = cap.capabilities & V4L2_CAP_DEVICE_CAPS ?
			cap.device_caps : cap.capabilities;

		if (!strncmp((char *)cap.driver, "unicam", 6))
			*unicam = true;
		if (caps & V4L2_CAP_VIDEO_CAPTURE && caps & V4L2_CAP_STREAMING) {
			struct v4l2_input in = { 0 };

			/* Only an HDMI receiver has DV timings; a camera or webcam doesn't. */
			if (xioctl(fd, VIDIOC_G_INPUT, &in.index) == 0 &&
			    xioctl(fd, VIDIOC_ENUMINPUT, &in) == 0 &&
			    in.capabilities & V4L2_IN_CAP_DV_TIMINGS)
				return fd;
		}
	}
	close(fd);
	return -1;
}

static bool chip_in_devicetree(void)
{
	char path[300], name[32];
	bool found = false;
	struct dirent *e;
	DIR *d = opendir("/sys/bus/i2c/devices");

	while (d && !found && (e = readdir(d))) {
		int fd, n;

		snprintf(path, sizeof path, "/sys/bus/i2c/devices/%s/name", e->d_name);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		n = read(fd, name, sizeof name - 1);
		close(fd);
		name[n > 0 ? n : 0] = 0;
		found = !strncmp(name, "tc358743", 8);
	}
	if (d)
		closedir(d);
	return found;
}

static bool find_device(struct capture *c)
{
	bool unicam = false;

	for (int i = 0; i < 64; i++) {
		char path[32];

		snprintf(path, sizeof path, "/dev/video%d", i);
		c->fd = open_hdmi_node(path, &unicam);
		if (c->fd >= 0) {
			strcpy(c->path, path);
			return true;
		}
	}
	if (chip_in_devicetree())
		c->hint = unicam ? HINT_MEDIA_CONTROLLER : HINT_CHIP_SILENT;
	else
		c->hint = unicam ? HINT_CAMERA_MODE : HINT_NONE;
	return false;
}

/* --- telling the source what we are --------------------------------------- */

static void write_edid(struct capture *c)
{
	uint8_t want[EDID_SIZE], have[EDID_SIZE];
	struct v4l2_edid e = { .blocks = EDID_SIZE / 128, .edid = have };

	edid_build(c->preset, want);
	/* Writing it unplugs us for a moment, so leave it alone when it's right. */
	if (xioctl(c->fd, VIDIOC_G_EDID, &e) == 0 && e.blocks == EDID_SIZE / 128 &&
	    !memcmp(want, have, EDID_SIZE))
		return;
	e = (struct v4l2_edid){ .blocks = EDID_SIZE / 128, .edid = want };
	if (xioctl(c->fd, VIDIOC_S_EDID, &e) < 0)
		fprintf(stderr, "zerokvm: S_EDID: %s\n", strerror(errno));
}

static bool cable_missing(struct capture *c)
{
	struct v4l2_control ctl = { .id = V4L2_CID_DV_RX_POWER_PRESENT };

	/* The source's 5 V line. Without the control, assume a cable. */
	return xioctl(c->fd, VIDIOC_G_CTRL, &ctl) == 0 && ctl.value == 0;
}

/* --- buffers -------------------------------------------------------------- */

/*
 * Buffers from a DMA heap are cached, so reading them is several times
 * faster than the driver's own, which arm64 maps uncached.
 */
static int open_heap(void)
{
	static const char *const names[] = {
		"vidbuf_cached", "linux,cma", "default_cma_region", "reserved",
	};

	if (getenv("ZEROKVM_NO_HEAP"))
		return -1;
	for (unsigned i = 0; i < sizeof names / sizeof *names; i++) {
		char path[64];
		int fd;

		snprintf(path, sizeof path, "/dev/dma_heap/%s", names[i]);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd >= 0)
			return fd;
	}
	return -1;
}

static void free_buffers(struct capture *c)
{
	struct v4l2_requestbuffers rb = {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.memory = c->dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP,
	};

	for (int i = 0; i < CAP_BUFS; i++) {
		if (c->buf[i].map)
			munmap(c->buf[i].map, c->buf[i].len);
		if (c->buf[i].fd >= 0)
			close(c->buf[i].fd);
		c->buf[i].map = NULL;
		c->buf[i].fd = -1;
	}
	if (c->nbufs)
		xioctl(c->fd, VIDIOC_REQBUFS, &rb);
	c->nbufs = 0;
	c->held = -1;
	c->synced = false;
}

static bool queue_buffer(struct capture *c, int i)
{
	struct v4l2_buffer b = {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.memory = c->dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP,
		.index = i,
	};

	if (c->dmabuf) {
		b.m.fd = c->buf[i].fd;
		b.length = c->buf[i].len;
	}
	return xioctl(c->fd, VIDIOC_QBUF, &b) == 0;
}

static bool heap_buffers(struct capture *c, uint32_t size)
{
	struct v4l2_requestbuffers rb = {
		.count = CAP_BUFS,
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.memory = V4L2_MEMORY_DMABUF,
	};
	int heap = open_heap();
	bool ok;

	if (heap < 0)
		return false;
	c->dmabuf = true;
	ok = xioctl(c->fd, VIDIOC_REQBUFS, &rb) == 0 && rb.count >= 3 && rb.count <= CAP_BUFS;
	c->nbufs = ok ? rb.count : 0;
	for (int i = 0; ok && i < c->nbufs; i++) {
		struct dma_heap_allocation_data a = {
			.len = (size + 4095) & ~4095u,
			.fd_flags = O_RDWR | O_CLOEXEC,
		};
		void *p;

		ok = false;
		if (xioctl(heap, DMA_HEAP_IOCTL_ALLOC, &a) < 0)
			break;
		c->buf[i].fd = a.fd;
		c->buf[i].len = a.len;
		p = mmap(NULL, a.len, PROT_READ, MAP_SHARED, a.fd, 0);
		if (p == MAP_FAILED)
			break;
		c->buf[i].map = p;
		ok = queue_buffer(c, i);
	}
	close(heap);
	if (!ok)
		free_buffers(c);
	return ok;
}

static bool driver_buffers(struct capture *c)
{
	struct v4l2_requestbuffers rb = {
		.count = CAP_BUFS,
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.memory = V4L2_MEMORY_MMAP,
	};

	c->dmabuf = false;
	if (xioctl(c->fd, VIDIOC_REQBUFS, &rb) < 0)
		return false;
	c->nbufs = rb.count;
	if (rb.count < 2 || rb.count > CAP_BUFS) {
		errno = ENOMEM;
		return false;
	}
	for (int i = 0; i < c->nbufs; i++) {
		struct v4l2_buffer b = {
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
			.memory = V4L2_MEMORY_MMAP,
			.index = i,
		};
		void *p;

		if (xioctl(c->fd, VIDIOC_QUERYBUF, &b) < 0)
			return false;
		p = mmap(NULL, b.length, PROT_READ, MAP_SHARED, c->fd, b.m.offset);
		if (p == MAP_FAILED)
			return false;
		c->buf[i].map = p;
		c->buf[i].len = b.length;
		if (!queue_buffer(c, i))
			return false;
	}
	return true;
}

/* --- streaming ------------------------------------------------------------ */

void cap_stop(struct capture *c)
{
	int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

	if (c->demo) {
		c->held = -1;
	} else if (c->fd >= 0) {
		cap_frame_done(c);
		if (c->nbufs)
			xioctl(c->fd, VIDIOC_STREAMOFF, &type);
		free_buffers(c);
	}
	if (c->state == CAP_STREAMING)
		c->state = CAP_NO_SIGNAL;
	c->next_tick_ms = 0;
}

static bool start(struct capture *c, struct v4l2_dv_timings *t)
{
	struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
	int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	uint32_t enc, quant;

	if (xioctl(c->fd, VIDIOC_S_DV_TIMINGS, t) < 0)
		return fail(c, "set timings");
	f.fmt.pix.width = c->w;
	f.fmt.pix.height = c->h;
	f.fmt.pix.pixelformat = V4L2_PIX_FMT_UYVY;
	f.fmt.pix.field = V4L2_FIELD_NONE;
	if (xioctl(c->fd, VIDIOC_S_FMT, &f) < 0)
		return fail(c, "set format");
	if (f.fmt.pix.pixelformat != V4L2_PIX_FMT_UYVY ||
	    f.fmt.pix.width > 1920 || f.fmt.pix.height > 1200 ||
	    f.fmt.pix.bytesperline < f.fmt.pix.width * 2) {
		errno = EINVAL;
		return fail(c, "format refused");
	}
	enc = f.fmt.pix.ycbcr_enc ? f.fmt.pix.ycbcr_enc :
		V4L2_MAP_YCBCR_ENC_DEFAULT(f.fmt.pix.colorspace);
	quant = f.fmt.pix.quantization ? f.fmt.pix.quantization :
		V4L2_MAP_QUANTIZATION_DEFAULT(0, f.fmt.pix.colorspace, enc);
	c->fmt = (struct frame){
		.w = f.fmt.pix.width,
		.h = f.fmt.pix.height,
		.stride = f.fmt.pix.bytesperline,
		.changed = { 0, 0, f.fmt.pix.width, f.fmt.pix.height },
		.bt709 = enc == V4L2_YCBCR_ENC_709 || enc == V4L2_YCBCR_ENC_XV709,
		.full_range = quant == V4L2_QUANTIZATION_FULL_RANGE,
	};
	if (!heap_buffers(c, f.fmt.pix.sizeimage) && !driver_buffers(c)) {
		fail(c, "video memory");
		free_buffers(c);
		return true;
	}
	c->fmt.slow_reads = !c->dmabuf;
	if (xioctl(c->fd, VIDIOC_STREAMON, &type) < 0) {
		fail(c, "start");
		free_buffers(c);
		return true;
	}
	fprintf(stderr, "zerokvm: %s %dx%d %.1f Hz, %s buffers, BT.%s\n", c->path, c->w, c->h,
		c->hz, c->dmabuf ? "cached" : "uncached", c->fmt.bt709 ? "709" : "601");
	c->last_frame_ms = now_ms();
	set_state(c, CAP_STREAMING);
	return true;
}

/* Look at the signal; start if it's one we can take. */
static bool probe(struct capture *c)
{
	struct v4l2_dv_timings t = { 0 };
	const struct v4l2_bt_timings *bt = &t.bt;
	double total;

	if (xioctl(c->fd, VIDIOC_QUERY_DV_TIMINGS, &t) < 0) {
		switch (errno) {
		case ENOLINK:
		case ENOLCK:
		case ENODATA:
			c->restarts = 0;
			return set_state(c, cable_missing(c) ? CAP_NO_CABLE : CAP_NO_SIGNAL);
		case ERANGE:
			c->w = bt->width;
			c->h = bt->height;
			return set_state(c, CAP_UNSUPPORTED);
		case ENODEV:
		case ENXIO:
			close(c->fd);
			c->fd = -1;
			c->hint = HINT_CHIP_SILENT;
			return set_state(c, CAP_NO_DEVICE);
		default:
			return fail(c, "read signal");
		}
	}
	if (c->w != (int)bt->width || c->h != (int)bt->height)
		c->restarts = 0;
	c->w = bt->width;
	c->h = bt->height;
	total = (double)V4L2_DV_BT_FRAME_WIDTH(bt) * V4L2_DV_BT_FRAME_HEIGHT(bt);
	c->hz = total > 0 ? bt->pixelclock / total : 0;
	if (bt->interlaced || c->w < 16 || c->h < 16)
		return set_state(c, CAP_UNSUPPORTED);
	if (c->restarts >= MAX_RESTARTS) {
		/* Try now and then: a new cable or mode may cure it. */
		c->restarts = 1;
		return set_state(c, CAP_NO_FRAMES);
	}
	return start(c, &t);
}

/* --- demo picture --------------------------------------------------------- */

static void demo_rect(struct capture *c, int x, int y, int w, int h, int Y, int U, int V)
{
	for (int j = y; j < y + h; j++)
		for (int i = x; i < x + w; i++) {
			uint8_t *p = c->demo_pix + j * c->fmt.stride + (i & ~1) * 2;

			p[0] = U;
			p[2] = V;
			p[1 + (i & 1) * 2] = Y;
		}
}

static void demo_text(struct capture *c, int x, int y, int zoom, const char *s, int Y)
{
	for (; *s; s++, x += 8 * zoom)
		for (int j = 0; j < 16; j++)
			for (int i = 0; i < 8; i++)
				if (font_big[*s - 32][j] & (0x80 >> i))
					demo_rect(c, x + i * zoom, y + j * zoom, zoom, zoom, Y, 128, 128);
}

static void demo_start(struct capture *c)
{
	static const uint8_t bars[7][3] = {
		{ 180, 128, 128 }, { 162, 44, 142 }, { 131, 156, 44 }, { 112, 72, 58 },
		{ 84, 184, 198 }, { 65, 100, 212 }, { 35, 212, 114 },
	};
	const struct edid_mode *m = &edid_modes[c->preset];

	free(c->demo_pix);
	c->w = m->w;
	c->h = m->h;
	c->hz = 30;
	c->fmt = (struct frame){ .w = c->w, .h = c->h, .stride = c->w * 2,
		.changed = { 0, 0, c->w, c->h } };
	c->demo_pix = malloc(c->fmt.stride * c->h);
	if (!c->demo_pix)
		abort();
	c->fmt.data = c->demo_pix;
	demo_rect(c, 0, 0, c->w, c->h, 60, 150, 118);
	for (int i = 0; i < 7; i++)
		demo_rect(c, i * (c->w / 7 & ~1), c->h * 3 / 4, c->w / 7 & ~1, c->h / 4,
			  bars[i][0], bars[i][1], bars[i][2]);
	demo_rect(c, 40, 40, c->w - 80, c->h / 2, 225, 128, 128);
	demo_rect(c, 40, 40, c->w - 80, 24, 110, 160, 110);
	demo_text(c, 48, 44, 1, "ZeroKVM demo - no adapter needed", 235);
	demo_text(c, 56, 80, 3, "Demo picture", 30);
	for (int i = 0; i < 6; i++)
		demo_text(c, 56, 144 + i * 20, 1,
			  "16 pixel text: The quick brown fox jumps over the lazy dog.", 30);
	set_state(c, CAP_STREAMING);
}

/* --- the outside ---------------------------------------------------------- */

void cap_init(struct capture *c, int preset, bool demo)
{
	*c = (struct capture){ .fd = -1, .held = -1, .preset = preset, .demo = demo };
	for (int i = 0; i < CAP_BUFS; i++)
		c->buf[i].fd = -1;
}

bool cap_tick(struct capture *c)
{
	int64_t t = now_ms();
	bool changed = false;

	if (t < c->next_tick_ms)
		return false;
	if (c->demo) {
		if (c->state != CAP_STREAMING)
			demo_start(c);
		else
			demo_rect(c, 40 + (c->frames * 8) % (c->w - 104), c->h * 5 / 8, 24, 24, 60, 150, 118);
		c->frames++;
		demo_rect(c, 40 + (c->frames * 8) % (c->w - 104), c->h * 5 / 8, 24, 24, 200, 60, 180);
		c->held = 0;
		c->next_tick_ms = t + 33;
		return true;
	}
	if (c->state == CAP_STREAMING) {
		if (t - c->last_frame_ms >= STALL_MS) {
			c->restarts++;
			cap_stop(c);
			probe(c);
			changed = true;
		}
	} else {
		if (c->fd < 0 && find_device(c)) {
			struct v4l2_event_subscription s = { .type = V4L2_EVENT_SOURCE_CHANGE };

			xioctl(c->fd, VIDIOC_SUBSCRIBE_EVENT, &s);
			write_edid(c);
			changed = true;
		}
		changed |= c->fd < 0 ? set_state(c, CAP_NO_DEVICE) : probe(c);
	}
	c->next_tick_ms = t + (c->fd < 0 ? SEARCH_MS : SIGNAL_MS);
	return changed;
}

short cap_events(const struct capture *c)
{
	if (c->fd < 0)
		return 0;
	/* A stopped node reports POLLERR for POLLIN, which would spin the loop. */
	return c->state == CAP_STREAMING ? POLLIN | POLLPRI : POLLPRI;
}

bool cap_ready(struct capture *c, short revents)
{
	bool news = false;

	if (revents & POLLPRI) {
		struct v4l2_event e = { 0 };
		bool moved = false;

		while (xioctl(c->fd, VIDIOC_DQEVENT, &e) == 0)
			moved |= e.type == V4L2_EVENT_SOURCE_CHANGE;
		if (moved) {
			cap_stop(c);
			probe(c);
			c->next_tick_ms = now_ms() + SIGNAL_MS;
			return true;
		}
	}
	while (c->state == CAP_STREAMING && revents & (POLLIN | POLLERR)) {
		struct v4l2_buffer b = {
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
			.memory = c->dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP,
		};

		if (xioctl(c->fd, VIDIOC_DQBUF, &b) < 0) {
			if (errno != EAGAIN) {
				/* The stream broke. The tick starts it again. */
				cap_stop(c);
				c->restarts++;
				c->next_tick_ms = now_ms() + SIGNAL_MS;
				return true;
			}
			break;
		}
		if (b.flags & V4L2_BUF_FLAG_ERROR) {
			queue_buffer(c, b.index);
			continue;
		}
		/* Keep the newest, give the one before back. */
		cap_frame_done(c);
		if (c->held >= 0)
			queue_buffer(c, c->held);
		c->held = b.index;
		c->frames++;
		c->restarts = 0;
		c->last_frame_ms = now_ms();
		news = true;
	}
	return news;
}

static void sync_buffer(struct capture *c, uint64_t flags)
{
	struct dma_buf_sync s = { .flags = flags | DMA_BUF_SYNC_READ };

	xioctl(c->buf[c->held].fd, DMA_BUF_IOCTL_SYNC, &s);
}

const struct frame *cap_frame(struct capture *c)
{
	if (c->state != CAP_STREAMING || c->held < 0)
		return NULL;
	c->fmt.serial = c->frames;
	if (!c->demo) {
		c->fmt.data = c->buf[c->held].map;
		if (c->dmabuf && !c->synced) {
			sync_buffer(c, DMA_BUF_SYNC_START);
			c->synced = true;
		}
	}
	return &c->fmt;
}

void cap_frame_done(struct capture *c)
{
	if (c->synced && c->held >= 0)
		sync_buffer(c, DMA_BUF_SYNC_END);
	c->synced = false;
}

void cap_set_preset(struct capture *c, int preset)
{
	c->preset = preset;
	cap_stop(c);
	if (c->fd >= 0) {
		write_edid(c);
		/* Give the source time to see the unplug. */
		c->next_tick_ms = now_ms() + SIGNAL_MS;
	}
}

void cap_close(struct capture *c)
{
	cap_stop(c);
	if (c->fd >= 0) {
		struct v4l2_edid none = { 0 };

		xioctl(c->fd, VIDIOC_S_EDID, &none);
		close(c->fd);
		c->fd = -1;
	}
	free(c->demo_pix);
	c->demo_pix = NULL;
}
