#define _GNU_SOURCE
#include "web.h"
#include "capture.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAR INT64_MAX
#define GAP_MS 33		/* no more than 30 pictures a second */

static struct rect around(struct rect a, struct rect b)
{
	int x, y, r, d;

	if (!a.w || !a.h)
		return b;
	if (!b.w || !b.h)
		return a;
	x = a.x < b.x ? a.x : b.x;
	y = a.y < b.y ? a.y : b.y;
	r = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w;
	d = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
	return (struct rect){ x, y, r - x, d - y };
}

static void drop_memory(struct web *w)
{
	if (w->mem)
		munmap(w->mem, w->size * WEB_BUFS);
	w->mem = NULL;
	w->w = w->h = 0;
	memset(w->buf, 0, sizeof w->buf);
}

static void ended(struct web *w)
{
	if (w->fd >= 0)
		close(w->fd);
	w->fd = -1;
	w->viewers = 0;
	drop_memory(w);
}

static bool say(struct web *w, const char *m)
{
	return w->fd >= 0 && send(w->fd, m, strlen(m), MSG_NOSIGNAL | MSG_DONTWAIT) > 0;
}

void web_init(struct web *w)
{
	*w = (struct web){ .fd = -1 };
}

static void fail(struct web *w, const char *why)
{
	ended(w);
	w->state = WEB_FAILED;
	if (!w->error[0])
		snprintf(w->error, sizeof w->error, "%s", why);
}

void web_start(struct web *w)
{
	const char *given = getenv("ZEROKVM_WEB");
	char path[300];
	ssize_t n;
	int s[2];

	if (w->fd >= 0)
		return;
	web_reap(w);
	if (w->child > 0) {
		/* The last one is still closing its port. It has nothing to save. */
		kill(w->child, SIGKILL);
		waitpid(w->child, NULL, 0);
	}
	web_init(w);
	w->owner = -1;
	if (given && *given) {
		snprintf(path, sizeof path, "%s", given);
	} else {
		n = readlink("/proc/self/exe", path, sizeof path - 5);
		if (n <= 0) {
			fail(w, strerror(errno));
			return;
		}
		strcpy(path + n, "-web");
	}
	if (access(path, X_OK) < 0) {
		fail(w, "The zerokvm-web program is missing.");
		return;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, s) < 0) {
		fail(w, strerror(errno));
		return;
	}
	w->child = fork();
	if (w->child == 0) {
		sigset_t none;

		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		signal(SIGUSR1, SIG_DFL);
		if (s[1] == 3)
			fcntl(3, F_SETFD, 0);
		else
			dup2(s[1], 3);
		execl(path, path, (char *)NULL);
		_exit(127);
	}
	close(s[1]);
	w->fd = s[0];
	if (w->child < 0) {
		fail(w, strerror(errno));
		return;
	}
	w->state = WEB_STARTING;
	say(w, "hello\t1");
}

void web_stop(struct web *w)
{
	ended(w);
	w->state = WEB_OFF;
	web_reap(w);
}

void web_reap(struct web *w)
{
	if (w->child > 0 && waitpid(w->child, NULL, WNOHANG) != 0)
		w->child = 0;
}

void web_new_password(struct web *w)
{
	say(w, "password");
}

/* --- from the program ------------------------------------------------------ */

/* Text for the screen: the fonts have only plain ASCII. */
static void keep(char *out, size_t size, const char *from)
{
	size_t n = 0;

	for (; from && *from && *from != '\t' && n + 1 < size; from++)
		out[n++] = *from >= ' ' && *from < 127 ? *from : '?';
	out[n] = 0;
}

static void set_viewers(struct web *w, int n)
{
	if (!w->viewers && n > 0) {
		/* It kept nothing: say and show everything again. */
		w->news = true;
		w->sent_ms = 0;
		w->status[0] = 0;
	}
	w->viewers = n;
}

/* Numbers after the word, each held to what it may be. False if one is missing. */
static bool numbers(const char *f, int count, const int (*limit)[2], int *out)
{
	for (int i = 0; i < count; i++) {
		char *end;
		long v;

		if (!f)
			return false;
		v = strtol(f, &end, 10);
		if (end == f || (*end && *end != '\t'))
			return false;
		out[i] = v < limit[i][0] ? limit[i][0] : v > limit[i][1] ? limit[i][1] : v;
		f = *end ? end + 1 : NULL;
	}
	return true;
}

bool web_read(struct web *w, struct web_msg *m)
{
	static const int key[][2] = { { 0, 255 }, { 0, 1 } }, one[][2] = { { 0, 1000 } },
		done[][2] = { { 0, WEB_BUFS - 1 }, { 0, INT32_MAX } },
		point[][2] = { { 0, 32767 }, { 0, 32767 }, { 0, 7 }, { -127, 127 } },
		move[][2] = { { -127, 127 }, { -127, 127 }, { 0, 7 }, { -127, 127 } };
	char s[4097], *f;
	ssize_t n;

	while (w->fd >= 0) {
		n = recv(w->fd, s, sizeof s - 1, MSG_DONTWAIT);
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			return false;
		*m = (struct web_msg){ .what = WEB_NEWS };
		if (n <= 0) {
			fail(w, w->state == WEB_STARTING ? "The web program didn't start." :
			     "The web program stopped.");
			return true;
		}
		s[n] = 0;
		f = strchr(s, '\t');
		if (f)
			*f++ = 0;
		if (!strcmp(s, "done")) {
			if (numbers(f, 2, done, m->n) && w->buf[m->n[0]].out &&
			    w->buf[m->n[0]].serial == (uint32_t)m->n[1])
				w->buf[m->n[0]].out = false;
			continue;
		}
		if (!strcmp(s, "ready")) {
			w->state = WEB_UP;
			keep(w->address, sizeof w->address, f);
			f = f ? strchr(f, '\t') : NULL;
			keep(w->fingerprint, sizeof w->fingerprint, f ? f + 1 : "");
			return true;
		}
		if (!strcmp(s, "password")) {
			keep(w->password, sizeof w->password, f);
			return true;
		}
		if (!strcmp(s, "failed")) {
			keep(w->error, sizeof w->error, f);
			continue;	/* it ends now, and that is told */
		}
		if (!strcmp(s, "viewers") && numbers(f, 1, one, m->n)) {
			set_viewers(w, m->n[0]);
			return true;
		}
		if (!strcmp(s, "take")) {
			m->what = WEB_TAKE;
			w->owner = -1;		/* it waits for an answer */
			return true;
		}
		if (!strcmp(s, "leave"))
			m->what = WEB_LEAVE;
		else if (!strcmp(s, "release"))
			m->what = WEB_RELEASE;
		else if (!strcmp(s, "key") && numbers(f, 2, key, m->n))
			m->what = WEB_KEY;
		else if (!strcmp(s, "point") && numbers(f, 4, point, m->n))
			m->what = WEB_POINT;
		else if (!strcmp(s, "move") && numbers(f, 4, move, m->n))
			m->what = WEB_MOVE;
		else
			continue;
		return true;
	}
	return false;
}

/* --- pictures --------------------------------------------------------------- */

void web_changed(struct web *w, const struct frame *f)
{
	if (!w->mem)
		return;
	w->unsent = around(w->unsent, f->changed);
	for (int i = 0; i < WEB_BUFS; i++)
		w->buf[i].old = around(w->buf[i].old, f->changed);
}

static int free_buffer(const struct web *w)
{
	for (int i = 0; i < WEB_BUFS; i++)
		if (!w->buf[i].out)
			return i;
	return -1;
}

int64_t web_due(const struct web *w, int64_t now)
{
	if (w->fd < 0 || !w->viewers || free_buffer(w) < 0)
		return FAR;
	if (!w->news && w->mem && !w->unsent.w)
		return FAR;
	return now - w->sent_ms >= GAP_MS ? 0 : w->sent_ms + GAP_MS;
}

/* New shared memory, for a picture of another size or kind. */
static bool new_memory(struct web *w, const struct frame *f)
{
	union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } u = { 0 };
	size_t size = (size_t)f->w * f->h * 2;
	char m[64];
	struct iovec v = { .iov_base = m };
	struct msghdr msg = {
		.msg_iov = &v, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof u.buf,
	};
	struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
	int fd = memfd_create("zerokvm-picture", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	void *p = MAP_FAILED;
	bool ok;

	drop_memory(w);
	if (fd < 0)
		return false;
	if (ftruncate(fd, size * WEB_BUFS) == 0 &&
	    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) == 0)
		p = mmap(NULL, size * WEB_BUFS, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		close(fd);
		return false;
	}
	v.iov_len = snprintf(m, sizeof m, "buffers\t%d\t%zu", WEB_BUFS, size);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof fd);
	memcpy(CMSG_DATA(c), &fd, sizeof fd);
	ok = sendmsg(w->fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT) > 0;
	close(fd);
	if (!ok) {
		munmap(p, size * WEB_BUFS);
		return false;
	}
	w->mem = p;
	w->size = size;
	w->w = f->w;
	w->h = f->h;
	w->format = f->format;
	w->unsent = (struct rect){ 0, 0, f->w, f->h };
	for (int i = 0; i < WEB_BUFS; i++)
		w->buf[i].old = w->unsent;
	return true;
}

void web_send(struct web *w, const struct frame *f, int64_t now)
{
	struct rect r;
	char m[200];
	uint8_t *to;
	int i;

	w->sent_ms = now;
	if ((!w->mem || w->w != f->w || w->h != f->h || w->format != f->format) && !new_memory(w, f))
		return;
	i = free_buffer(w);
	if (i < 0)
		return;
	r = w->buf[i].old;
	to = w->mem + i * w->size;
	/* A picture of pairs of pixels is copied in pairs. */
	if (r.x & 1) {
		r.x--;
		r.w++;
	}
	for (int y = r.y; y < r.y + r.h; y++)
		memcpy(to + ((size_t)y * f->w + r.x) * 2, f->data + (size_t)y * f->stride + r.x * 2,
		       (size_t)r.w * 2);
	w->buf[i].old = (struct rect){ 0 };
	r = w->news ? (struct rect){ 0, 0, f->w, f->h } : w->unsent;
	w->serial = (w->serial + 1) & INT32_MAX;
	snprintf(m, sizeof m, "frame\t%d\t%u\t%d\t%d\t%d\t%s\t%d\t%d\t%d\t%d\t%d\t%d", i, w->serial,
		 f->w, f->h, f->w * 2, f->format == PIX_UYVY ? "uyvy" : "rgb565", f->bt709,
		 f->full_range, r.x, r.y, r.w, r.h);
	if (!say(w, m))
		return;
	w->buf[i].out = true;
	w->buf[i].serial = w->serial;
	w->unsent = (struct rect){ 0 };
	w->news = false;
	w->status[0] = 0;
}

/* --- the rest ------------------------------------------------------------- */

void web_status(struct web *w, const struct words *t)
{
	char m[sizeof w->status];

	if (w->fd < 0 || !w->viewers)
		return;
	snprintf(m, sizeof m, "status\t%s\t%s\t%s\t%s\t%s", t->trouble ? "error" : "waiting", t->title,
		 t->line[0], t->line[1], t->line[2]);
	if (strcmp(m, w->status) && say(w, m)) {
		strcpy(w->status, m);
		w->news = true;		/* the next picture ends it, even if it is the same one */
	}
}

void web_keys(struct web *w, enum hid_state s, const char *words)
{
	char m[sizeof w->keys];

	snprintf(m, sizeof m, "keys\t%s\t%s", s == HID_READY ? "ready" : s == HID_ASLEEP ? "asleep" : "off",
		 words);
	if (w->fd >= 0 && strcmp(m, w->keys) && say(w, m))
		strcpy(w->keys, m);
}

void web_owner(struct web *w, enum owner o)
{
	static const char *const m[] = { "control\tnone", "control\tdevice", "control\tweb" };

	if (w->fd >= 0 && w->owner != (int)o && say(w, m[o]))
		w->owner = o;
}
