#include "adapter.h"
#include "capture.h"
#include "edid.h"
#include "hid.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <turbojpeg.h>
#include <unistd.h>

#define SEARCH_MS 1500		/* between looks for an adapter */
#define RETRY_MS 2000		/* after something failed */
#define STALL_MS 3000		/* no picture for this long: start again */
#define FASTEST 30		/* pictures a second; more only costs battery */

#define CAPTURE V4L2_BUF_TYPE_VIDEO_CAPTURE

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do
		r = ioctl(fd, req, arg);
	while (r < 0 && errno == EINTR);
	return r;
}

/* Tell the rest of the app. */
static bool update(struct adapter *a, enum adapter_state st, bool news)
{
	news |= a->state != st;
	a->state = st;
	a->s.live = st == AD_STREAMING;
	a->s.absent = st == AD_NONE;
	return news;
}

static void stop(struct adapter *a)
{
	struct v4l2_requestbuffers rb = { .type = CAPTURE, .memory = V4L2_MEMORY_MMAP };
	int type = CAPTURE;

	if (a->fd >= 0 && a->nbufs)
		xioctl(a->fd, VIDIOC_STREAMOFF, &type);
	for (int i = 0; i < ADAPTER_BUFS; i++) {
		if (a->buf[i].map)
			munmap(a->buf[i].map, a->buf[i].len);
		a->buf[i].map = NULL;
	}
	if (a->fd >= 0 && a->nbufs)
		xioctl(a->fd, VIDIOC_REQBUFS, &rb);
	a->nbufs = 0;
	a->held = -1;
	a->out.data = NULL;
}

static void unplug(struct adapter *a)
{
	stop(a);
	if (a->fd >= 0)
		close(a->fd);
	a->fd = -1;
}

static bool fail(struct adapter *a, const char *what)
{
	int e = errno;

	unplug(a);
	a->s.next_ms = now_ms() + (e == ENODEV ? 0 : RETRY_MS);
	if (e == ENODEV)		/* pulled out meanwhile */
		return update(a, AD_NONE, true);
	if (e == EBUSY)
		snprintf(a->error, sizeof a->error, "Another app is using the adapter.");
	else
		snprintf(a->error, sizeof a->error, "%s: %s", what, strerror(e));
	fprintf(stderr, "zerokvm: USB adapter: %s\n", a->error);
	return update(a, AD_FAILED, true);
}

/* --- finding it and agreeing on a picture ---------------------------------- */

static bool offers(int fd, uint32_t format)
{
	struct v4l2_fmtdesc d = { .type = CAPTURE };

	for (; xioctl(fd, VIDIOC_ENUM_FMT, &d) == 0; d.index++)
		if (d.pixelformat == format)
			return true;
	return false;
}

static bool find(struct adapter *a)
{
	for (int i = 0; i < 64; i++) {
		struct v4l2_capability cap = { 0 };
		char path[32];
		int fd;

		snprintf(path, sizeof path, "/dev/video%d", i);
		fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		/* An adapter has a second node, for notes about the pictures: not that one. */
		if (xioctl(fd, VIDIOC_QUERYCAP, &cap) == 0 && !strcmp((char *)cap.driver, "uvcvideo") &&
		    cap.device_caps & V4L2_CAP_VIDEO_CAPTURE) {
			a->jpeg = offers(fd, V4L2_PIX_FMT_MJPEG);
			if (a->jpeg || offers(fd, V4L2_PIX_FMT_YUYV)) {
				a->fd = fd;
				fprintf(stderr, "zerokvm: %s is %.32s\n", path, cap.card);
				return true;
			}
		}
		close(fd);
	}
	return false;
}

/* Of the sizes it has, the one closest to what is wanted, and rather a smaller one. */
static void pick_size(struct adapter *a, uint32_t format)
{
	const struct edid_mode *want = &edid_modes[a->preset];
	struct v4l2_frmsizeenum e = { .pixel_format = format };
	long best = -1;

	a->w = want->w;
	a->h = want->h;
	for (; xioctl(a->fd, VIDIOC_ENUM_FRAMESIZES, &e) == 0 && e.type == V4L2_FRMSIZE_TYPE_DISCRETE; e.index++) {
		int w = e.discrete.width, h = e.discrete.height;
		long off = labs((long)w * h - (long)want->w * want->h) * 2 + labs((long)w * want->h - (long)h * want->w);

		if (w > 1920 || h > 1200)
			continue;
		if (w > want->w || h > want->h)
			off *= 2;
		if (best < 0 || off < best) {
			best = off;
			a->w = w;
			a->h = h;
		}
	}
}

static void pick_rate(struct adapter *a, uint32_t format)
{
	struct v4l2_frmivalenum e = { .pixel_format = format, .width = a->w, .height = a->h };
	struct v4l2_streamparm p = { .type = CAPTURE };
	struct v4l2_fract best = { 1, FASTEST };
	double rate = 0;

	/* The fastest that isn't too fast, or else the slowest. */
	for (; xioctl(a->fd, VIDIOC_ENUM_FRAMEINTERVALS, &e) == 0 && e.type == V4L2_FRMIVAL_TYPE_DISCRETE; e.index++) {
		double r = e.discrete.numerator ? (double)e.discrete.denominator / e.discrete.numerator : 0;
		bool slow = r <= FASTEST + 0.5, was_slow = rate <= FASTEST + 0.5;

		if (rate == 0 || (slow && (!was_slow || r > rate)) || (!slow && !was_slow && r < rate)) {
			rate = r;
			best = e.discrete;
		}
	}
	p.parm.capture.timeperframe = best;
	xioctl(a->fd, VIDIOC_S_PARM, &p);
	best = p.parm.capture.timeperframe;
	a->s.hz = best.numerator ? (double)best.denominator / best.numerator : 0;
}

static bool queue(struct adapter *a, int i)
{
	struct v4l2_buffer b = { .type = CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = i };

	return xioctl(a->fd, VIDIOC_QBUF, &b) == 0;
}

static bool start(struct adapter *a)
{
	uint32_t format = a->jpeg ? V4L2_PIX_FMT_MJPEG : V4L2_PIX_FMT_YUYV;
	struct v4l2_format f = { .type = CAPTURE };
	struct v4l2_requestbuffers rb = { .count = ADAPTER_BUFS, .type = CAPTURE, .memory = V4L2_MEMORY_MMAP };
	int type = CAPTURE;

	pick_size(a, format);
	f.fmt.pix.width = a->w;
	f.fmt.pix.height = a->h;
	f.fmt.pix.pixelformat = format;
	f.fmt.pix.field = V4L2_FIELD_ANY;
	if (xioctl(a->fd, VIDIOC_S_FMT, &f) < 0)
		return fail(a, "Setting the size");
	a->w = f.fmt.pix.width;
	a->h = f.fmt.pix.height;
	a->stride = f.fmt.pix.bytesperline;
	if (f.fmt.pix.pixelformat != format || a->w < 16 || a->h < 16 || a->w > 1920 || a->h > 1200 ||
	    (!a->jpeg && a->stride < a->w * 2)) {
		errno = EINVAL;
		return fail(a, "Setting the size");
	}
	pick_rate(a, format);
	if (xioctl(a->fd, VIDIOC_REQBUFS, &rb) < 0)
		return fail(a, "Memory");
	a->nbufs = rb.count;
	if (rb.count < 2 || rb.count > ADAPTER_BUFS) {
		errno = ENOMEM;
		return fail(a, "Memory");
	}
	for (int i = 0; i < a->nbufs; i++) {
		struct v4l2_buffer b = { .type = CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = i };
		void *p;

		if (xioctl(a->fd, VIDIOC_QUERYBUF, &b) < 0)
			return fail(a, "Memory");
		p = mmap(NULL, b.length, PROT_READ, MAP_SHARED, a->fd, b.m.offset);
		if (p == MAP_FAILED)
			return fail(a, "Memory");
		a->buf[i].map = p;
		a->buf[i].len = b.length;
		if (!queue(a, i))
			return fail(a, "Memory");
	}
	if (xioctl(a->fd, VIDIOC_STREAMON, &type) < 0)
		return fail(a, "Starting");
	fprintf(stderr, "zerokvm: USB adapter: %dx%d %.0f Hz, %s\n", a->w, a->h, a->s.hz, a->jpeg ? "JPEG" : "YUYV");
	a->last_ms = now_ms();
	return true;
}

/* --- unpacking ------------------------------------------------------------- */

static bool room(uint8_t **p, size_t *have, size_t want)
{
	uint8_t *n;

	if (*have >= want)
		return true;
	n = realloc(*p, want);
	if (!n)
		return false;
	*p = n;
	*have = want;
	return true;
}

static bool unpack_jpeg(struct adapter *a, const uint8_t *jpeg, size_t n)
{
	int sub, w, h, cw, ch, down, across;
	unsigned char *plane[3];
	int stride[3];

	if (!a->tj)
		a->tj = tj3Init(TJINIT_DECOMPRESS);
	if (!a->tj || tj3DecompressHeader(a->tj, jpeg, n) < 0)
		return false;
	sub = tj3Get(a->tj, TJPARAM_SUBSAMP);
	w = tj3Get(a->tj, TJPARAM_JPEGWIDTH);
	h = tj3Get(a->tj, TJPARAM_JPEGHEIGHT);
	/* Four across or down has never been seen in an adapter. */
	if (w < 16 || h < 16 || w > 1920 || h > 1200 || sub < 0 || sub == TJSAMP_411 || sub == TJSAMP_441 ||
	    tj3Get(a->tj, TJPARAM_COLORSPACE) == TJCS_RGB)
		return false;
	cw = sub == TJSAMP_GRAY ? 0 : tj3YUVPlaneWidth(1, w, sub);
	ch = sub == TJSAMP_GRAY ? 0 : tj3YUVPlaneHeight(1, h, sub);
	stride[0] = tj3YUVPlaneWidth(0, w, sub);
	stride[1] = stride[2] = cw;
	if (!room(&a->planes, &a->planes_size, (size_t)stride[0] * tj3YUVPlaneHeight(0, h, sub) + 2 * (size_t)cw * ch))
		return false;
	plane[0] = a->planes;
	plane[1] = plane[0] + (size_t)stride[0] * tj3YUVPlaneHeight(0, h, sub);
	plane[2] = plane[1] + (size_t)cw * ch;
	/* A warning still gives a picture: some adapters add bytes that don't belong there. */
	if (tj3DecompressToYUVPlanes8(a->tj, jpeg, n, plane, stride) < 0 &&
	    tj3GetErrorCode(a->tj) != TJERR_WARNING)
		return false;

	w &= ~1;
	if (!room(&a->pix, &a->pix_size, (size_t)w * 2 * h))
		return false;
	across = sub == TJSAMP_444 || sub == TJSAMP_440 ? 2 : 1;	/* chroma to skip a pair of pixels */
	down = sub == TJSAMP_420 || sub == TJSAMP_440 ? 1 : 0;
	for (int y = 0; y < h; y++) {
		const uint8_t *restrict Y = plane[0] + (size_t)y * stride[0];
		const uint8_t *restrict U = plane[1] + (size_t)(y >> down) * cw;
		const uint8_t *restrict V = plane[2] + (size_t)(y >> down) * cw;
		uint8_t *restrict o = a->pix + (size_t)y * w * 2;

		if (!cw)
			for (int x = 0; x < w; x++) {
				o[2 * x] = 128;
				o[2 * x + 1] = Y[x];
			}
		else if (across == 1)
			for (int x = 0; x < w / 2; x++) {
				o[4 * x] = U[x];
				o[4 * x + 1] = Y[2 * x];
				o[4 * x + 2] = V[x];
				o[4 * x + 3] = Y[2 * x + 1];
			}
		else
			for (int x = 0; x < w / 2; x++) {
				o[4 * x] = U[2 * x];
				o[4 * x + 1] = Y[2 * x];
				o[4 * x + 2] = V[2 * x];
				o[4 * x + 3] = Y[2 * x + 1];
			}
	}
	/* JPEG's own colours are BT.601, all 256 steps. */
	a->out = (struct frame){ .w = w, .h = h, .stride = w * 2, .full_range = true };
	return true;
}

static bool unpack_yuyv(struct adapter *a, const uint8_t *in, size_t n)
{
	if (n < (size_t)a->stride * a->h || !room(&a->pix, &a->pix_size, (size_t)a->stride * a->h))
		return false;
	for (int y = 0; y < a->h; y++) {
		const uint8_t *restrict i = in + (size_t)y * a->stride;
		uint8_t *restrict o = a->pix + (size_t)y * a->stride;

		for (int x = 0; x < a->w; x++) {
			o[2 * x] = i[2 * x + 1];
			o[2 * x + 1] = i[2 * x];
		}
	}
	a->out = (struct frame){ .w = a->w & ~1, .h = a->h, .stride = a->stride };
	return true;
}

/* --- as a source ----------------------------------------------------------- */

static bool tick(struct source *s)
{
	struct adapter *a = (struct adapter *)s;
	int64_t t = now_ms();

	if (t < s->next_ms)
		return false;
	if (a->nbufs) {
		if (t - a->last_ms < STALL_MS) {
			s->next_ms = a->last_ms + STALL_MS;
			return false;
		}
		unplug(a);		/* look again from the start */
		update(a, AD_SILENT, true);
	}
	if (a->fd < 0 && !find(a)) {
		s->next_ms = t + SEARCH_MS;
		return update(a, AD_NONE, false);
	}
	if (!start(a))
		return true;
	s->next_ms = t + STALL_MS;
	/* Until something comes, "nothing arrives" stays the better answer. */
	return a->state == AD_SILENT || update(a, AD_STARTING, true);
}

static int wait_for(struct source *s, short *events)
{
	const struct adapter *a = (struct adapter *)s;

	*events = POLLIN;
	return a->nbufs ? a->fd : -1;
}

static bool ready(struct source *s, short revents)
{
	struct adapter *a = (struct adapter *)s;
	struct v4l2_buffer b;
	bool news = false;

	(void)revents;
	while (a->nbufs) {
		b = (struct v4l2_buffer){ .type = CAPTURE, .memory = V4L2_MEMORY_MMAP };
		if (xioctl(a->fd, VIDIOC_DQBUF, &b) < 0) {
			if (errno == EAGAIN)
				break;
			return fail(a, "Reading");
		}
		if (b.flags & V4L2_BUF_FLAG_ERROR || !b.bytesused || b.bytesused > a->buf[b.index].len) {
			queue(a, b.index);
			continue;
		}
		/* Keep the newest. It is unpacked only when somebody asks for it. */
		if (a->held >= 0)
			queue(a, a->held);
		a->held = b.index;
		a->held_bytes = b.bytesused;
		a->last_ms = now_ms();
		s->frames++;
		news = true;
	}
	return news ? update(a, AD_STREAMING, true) : false;
}

static const struct frame *frame(struct source *s)
{
	struct adapter *a = (struct adapter *)s;

	if (a->held >= 0 && a->unpacked != s->frames) {
		const uint8_t *in = a->buf[a->held].map;

		a->unpacked = s->frames;
		if (a->jpeg ? unpack_jpeg(a, in, a->held_bytes) : unpack_yuyv(a, in, a->held_bytes)) {
			a->out.data = a->pix;
			a->out.format = PIX_UYVY;
			a->out.changed = (struct rect){ 0, 0, a->out.w, a->out.h };
			a->out.serial = s->frames;
		} else {
			/* A spoiled one: the one before stays. Some leave the decoder refusing
			 * good ones as well, so the next starts with a new one. */
			tj3Destroy(a->tj);
			a->tj = NULL;
		}
	}
	return s->live && a->out.data ? &a->out : NULL;
}

static void done(struct source *s)
{
	(void)s;
}

static void words(struct source *s, struct words *w)
{
	const struct adapter *a = (struct adapter *)s;

	*w = (struct words){ .title = "Starting the USB adapter" };
	switch (a->state) {
	case AD_NONE:
		w->title = "Plug in the USB adapter";
		if (hid_switch_on_host()) {
			strcpy(w->line[0], "Into the USB-A port on the left. The HDMI");
			strcpy(w->line[1], "cable goes from the computer to the adapter.");
		} else {
			w->title = "No USB adapter";
			strcpy(w->line[0], "Set the side switch to Host: the USB-A port");
			strcpy(w->line[1], "is off while it's on Slave. Then plug the");
			strcpy(w->line[2], "adapter in there.");
		}
		break;
	case AD_SILENT:
		w->title = "The adapter sends no picture";
		w->trouble = true;
		strcpy(w->line[0], "Check the HDMI cable, and wake the computer.");
		strcpy(w->line[1], "If that isn't it, pull the adapter out");
		strcpy(w->line[2], "and plug it in again.");
		break;
	case AD_FAILED:
		w->title = "The USB adapter doesn't work";
		w->trouble = true;
		snprintf(w->line[0], sizeof w->line[0], "%s", a->error);
		strcpy(w->line[1], "Trying again.");
		break;
	case AD_STARTING:
	case AD_STREAMING:
		break;
	}
}

static void rest(struct source *s)
{
	struct adapter *a = (struct adapter *)s;

	unplug(a);
	s->next_ms = 0;
	update(a, AD_STARTING, true);
}

static void set_mode(struct source *s, int preset)
{
	((struct adapter *)s)->preset = preset;
	rest(s);
}

static void close_it(struct source *s)
{
	struct adapter *a = (struct adapter *)s;

	rest(s);
	tj3Destroy(a->tj);
	free(a->planes);
	free(a->pix);
	a->tj = NULL;
	a->planes = a->pix = NULL;
	a->planes_size = a->pix_size = 0;
}

void adapter_init(struct adapter *a, int preset)
{
	*a = (struct adapter){ .fd = -1, .held = -1, .preset = preset, .state = AD_STARTING };
	a->s = (struct source){
		.whole = true, .tick = tick, .wait = wait_for, .ready = ready, .frame = frame, .done = done,
		.words = words, .set_mode = set_mode, .rest = rest, .close = close_it,
	};
}
