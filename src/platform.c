#include "platform.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

static int open_first(const char *const *paths, int n, int flags)
{
	for (int i = 0; i < n; i++) {
		int fd = paths[i] && *paths[i] ? open(paths[i], flags | O_CLOEXEC) : -1;

		if (fd >= 0)
			return fd;
	}
	return -1;
}

bool panel_open(struct panel *p)
{
	const char *const paths[] = {
		getenv("LV_LINUX_FBDEV_DEVICE"), getenv("APPLAUNCH_LINUX_FBDEV_DEVICE"), "/dev/fb_lcd",
	};
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;
	void *m;

	p->stale = true;
	p->fd = open_first(paths, 3, O_RDWR);
	if (p->fd < 0) {
		fprintf(stderr, "zerokvm: no screen: %s\n", strerror(errno));
		return false;
	}
	if (ioctl(p->fd, FBIOGET_VSCREENINFO, &var) < 0 || ioctl(p->fd, FBIOGET_FSCREENINFO, &fix) < 0 ||
	    var.bits_per_pixel != 16 || var.xres < SCREEN_W || var.yres < SCREEN_H) {
		fprintf(stderr, "zerokvm: needs a 16-bit screen of 320x170 or more\n");
		close(p->fd);
		return false;
	}
	p->stride = fix.line_length;
	p->len = p->stride * SCREEN_H;
	m = mmap(NULL, p->len, PROT_READ | PROT_WRITE, MAP_SHARED, p->fd, 0);
	if (m == MAP_FAILED) {
		fprintf(stderr, "zerokvm: screen: %s\n", strerror(errno));
		close(p->fd);
		return false;
	}
	p->map = m;
	return true;
}

int panel_show(struct panel *p, const uint16_t *pix)
{
	int rows = 0;

	/* Each written row goes over SPI, so leave out the ones that didn't change. */
	for (int y = 0; y < SCREEN_H; y++) {
		const uint16_t *src = pix + y * SCREEN_W;
		uint16_t *old = p->shown + y * SCREEN_W;

		if (!p->stale && !memcmp(src, old, SCREEN_W * 2))
			continue;
		memcpy(old, src, SCREEN_W * 2);
		memcpy(p->map + y * p->stride, src, SCREEN_W * 2);
		rows++;
	}
	p->stale = false;
	return rows;
}

void panel_close(struct panel *p)
{
	munmap(p->map, p->len);
	close(p->fd);
}

int keyboard_open(void)
{
	const char *const paths[] = {
		getenv("LV_LINUX_KEYBOARD_DEVICE"), getenv("APPLAUNCH_LINUX_KEYBOARD_DEVICE"),
		"/dev/input/cardputer-zero-internal", "/dev/input/by-path/platform-3f804000.i2c-event",
	};

	/* Never grabbed: the OS watches it for Esc held and Fn+Tab. */
	return open_first(paths, 4, O_RDONLY | O_NONBLOCK);
}

int keyboard_read(int fd, int *code, int *value)
{
	struct input_event e;
	ssize_t n;

	while ((n = read(fd, &e, sizeof e)) == sizeof e) {
		if (e.type != EV_KEY)
			continue;
		*code = e.code;
		*value = e.value;
		return 1;
	}
	return n < 0 && (errno == EAGAIN || errno == EINTR) ? 0 : -1;
}

int link_open(void)
{
	const char *s = getenv("GH0ST_SHELL_FD");
	int fd = s && *s ? atoi(s) : -1;

	if (fd < 3 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
		return -1;
	link_send(fd, "hello\t5");
	return fd;
}

void link_send(int fd, const char *msg)
{
	if (fd >= 0)
		(void)!send(fd, msg, strlen(msg), MSG_NOSIGNAL | MSG_DONTWAIT);
}

enum link_msg link_read(int fd)
{
	static char buf[8193];
	ssize_t n = recv(fd, buf, sizeof buf - 1, MSG_DONTWAIT);

	if (n < 0)
		return errno == EAGAIN || errno == EINTR ? LINK_NONE : LINK_GONE;
	if (n == 0)
		return LINK_GONE;
	buf[n] = 0;
	buf[strcspn(buf, "\t")] = 0;
	return !strcmp(buf, "pause") ? LINK_PAUSE : !strcmp(buf, "resume") ? LINK_RESUME : LINK_OTHER;
}
