/*
 * The part that needs root: a USB gadget with a keyboard and a mouse, built
 * in configfs. It takes only reports, on the socket it got as stdin, and
 * takes the gadget down when that socket closes.
 */
#include "hid.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#define CONFIGFS "/sys/kernel/config"
#define GADGET CONFIGFS "/usb_gadget/zerokvm"

/* The boot keyboard of the USB HID specification, so it works in a BIOS too. */
static const uint8_t keyboard_desc[] = {
	0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
	0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x03, 0x95, 0x05, 0x75, 0x01,
	0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x03, 0x95, 0x06,
	0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xc0,
};
/*
 * A mouse that says where the pointer is, not how far it moved, so the app
 * always knows its place on the computer's screen: three buttons, X and Y
 * from 0 to 32767, and a wheel.
 */
static const uint8_t mouse_desc[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03,
	0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x03,
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81,
	0x02, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0xc0, 0xc0,
};

#define QUEUE 64
static struct function {
	const char *name, *subclass, *protocol;
	const uint8_t *desc;
	int desc_len, len, fd;
	uint8_t queue[QUEUE][KEYBOARD_REPORT];
	int count;
} functions[2] = {
	{ .name = "keyboard", .subclass = "1", .protocol = "1", .desc = keyboard_desc,
	  .desc_len = sizeof keyboard_desc, .len = KEYBOARD_REPORT, .fd = -1 },
	{ .name = "mouse", .subclass = "0", .protocol = "0", .desc = mouse_desc,
	  .desc_len = sizeof mouse_desc, .len = MOUSE_REPORT, .fd = -1 },
};

static void say(const char *fmt, ...)
{
	char m[128];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(m, sizeof m, fmt, ap);
	va_end(ap);
	(void)!send(0, m, strlen(m), MSG_NOSIGNAL);
}

static bool put_bytes(const char *path, const void *data, size_t n)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	bool ok = fd >= 0 && write(fd, data, n) == (ssize_t)n;
	int e = errno;

	if (fd >= 0)
		close(fd);
	errno = e;
	return ok;
}

static bool put_in(const char *dir, const char *name, const char *value)
{
	char path[256];

	snprintf(path, sizeof path, "%s/%s", dir, name);
	return put_bytes(path, value, strlen(value));
}

static bool make_dir(const char *path)
{
	return mkdir(path, 0755) == 0 || errno == EEXIST;
}

static void teardown(void)
{
	char p[256];

	put_in(GADGET, "UDC", "\n");
	for (int i = 0; i < 2; i++) {
		if (functions[i].fd >= 0)
			close(functions[i].fd);
		functions[i].fd = -1;
		snprintf(p, sizeof p, GADGET "/configs/c.1/hid.%s", functions[i].name);
		unlink(p);
	}
	rmdir(GADGET "/configs/c.1/strings/0x409");
	rmdir(GADGET "/configs/c.1");
	for (int i = 0; i < 2; i++) {
		snprintf(p, sizeof p, GADGET "/functions/hid.%s", functions[i].name);
		rmdir(p);
	}
	rmdir(GADGET "/strings/0x409");
	rmdir(GADGET);
}

static bool build(void)
{
	char dir[256], link[256], num[8];

	if (!make_dir(GADGET) || !put_in(GADGET, "idVendor", "0x1d6b") ||
	    !put_in(GADGET, "idProduct", "0x0104") || !put_in(GADGET, "bcdDevice", "0x0100") ||
	    !put_in(GADGET, "bcdUSB", "0x0200") || !make_dir(GADGET "/strings/0x409") ||
	    !put_in(GADGET "/strings/0x409", "manufacturer", "ZeroKVM") ||
	    !put_in(GADGET "/strings/0x409", "product", "ZeroKVM keyboard and mouse") ||
	    !make_dir(GADGET "/configs/c.1") ||
	    /* Self-powered, and may wake the computer. */
	    !put_in(GADGET "/configs/c.1", "bmAttributes", "0xe0") ||
	    !put_in(GADGET "/configs/c.1", "MaxPower", "100") ||
	    !make_dir(GADGET "/configs/c.1/strings/0x409") ||
	    !put_in(GADGET "/configs/c.1/strings/0x409", "configuration", "Keyboard and mouse"))
		return false;
	for (int i = 0; i < 2; i++) {
		struct function *f = &functions[i];
		char desc[300];

		snprintf(dir, sizeof dir, GADGET "/functions/hid.%s", f->name);
		snprintf(link, sizeof link, GADGET "/configs/c.1/hid.%s", f->name);
		snprintf(num, sizeof num, "%d", f->len);
		snprintf(desc, sizeof desc, "%s/report_desc", dir);
		if (!make_dir(dir) || !put_in(dir, "subclass", f->subclass) ||
		    !put_in(dir, "protocol", f->protocol) || !put_in(dir, "report_length", num) ||
		    !put_bytes(desc, f->desc, f->desc_len))
			return false;
		put_in(dir, "wakeup_on_write", "1");	/* older kernels lack it */
		if (symlink(dir, link) < 0)
			return false;
	}
	return true;
}

static bool find_udc(char *out, size_t n)
{
	DIR *d = opendir("/sys/class/udc");
	struct dirent *e;
	bool found = false;

	while (d && !found && (e = readdir(d)))
		if (e->d_name[0] != '.') {
			snprintf(out, n, "%.60s", e->d_name);
			found = true;
		}
	if (d)
		closedir(d);
	return found;
}

/* The node of a function, by the number configfs gives; root's alone. */
static bool open_node(struct function *f)
{
	char p[256], text[32] = "";
	unsigned maj, min;
	struct stat st;
	int fd;

	snprintf(p, sizeof p, GADGET "/functions/hid.%s/dev", f->name);
	fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || read(fd, text, sizeof text - 1) <= 0)
		return false;
	close(fd);
	if (sscanf(text, "%u:%u", &maj, &min) != 2)
		return false;
	for (int tries = 0; tries < 100; tries++) {
		snprintf(p, sizeof p, "/dev/hidg%u", min);
		f->fd = open(p, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (f->fd >= 0) {
			if (fstat(f->fd, &st) == 0 && st.st_rdev == makedev(maj, min)) {
				(void)!fchown(f->fd, 0, 0);
				fchmod(f->fd, 0600);
				return true;
			}
			close(f->fd);
			f->fd = -1;
		}
		usleep(20000);
	}
	return false;
}

static void enqueue(struct function *f, const uint8_t *r)
{
	if (f == &functions[1] && f->count) {
		uint8_t *last = f->queue[f->count - 1];

		/* A later place replaces an earlier one that hasn't gone yet. */
		if (last[0] == r[0] && !last[5] && !r[5]) {
			memcpy(last, r, f->len);
			return;
		}
	}
	if (f->count == QUEUE) {
		/* The computer stopped listening: keep only the newest, so no key sticks. */
		f->count = 0;
	}
	memcpy(f->queue[f->count++], r, f->len);
}

static void flush(struct function *f)
{
	while (f->count) {
		ssize_t n = write(f->fd, f->queue[0], f->len);

		if (n < 0 && errno == EAGAIN)
			return;
		if (n < 0 && errno != EINTR)
			f->count = 1;	/* no computer: drop what waits */
		if (n < 0 && errno == EINTR)
			continue;
		memmove(f->queue[0], f->queue[1], (--f->count) * sizeof f->queue[0]);
	}
}

static volatile sig_atomic_t stop;

static void on_signal(int s)
{
	(void)s;
	stop = 1;
}

int usb_helper_main(void)
{
	struct sigaction sa = { .sa_handler = on_signal };
	char udc[64], path[128], last[32] = "";
	struct stat st;
	int state;

	if (fstat(0, &st) < 0 || !S_ISSOCK(st.st_mode))
		return 2;
	if (geteuid() != 0) {
		say("error Root access was refused.");
		return 1;
	}
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);

	if (access(CONFIGFS "/usb_gadget", F_OK) < 0) {
		pid_t p = fork();

		if (p == 0) {
			execl("/usr/sbin/modprobe", "modprobe", "libcomposite", (char *)NULL);
			execl("/sbin/modprobe", "modprobe", "libcomposite", (char *)NULL);
			_exit(127);
		}
		waitpid(p, NULL, 0);
		if (access(CONFIGFS "/usb_gadget", F_OK) < 0)
			mount("none", CONFIGFS, "configfs", 0, NULL);
	}
	teardown();	/* one left by a helper that was killed */
	if (!find_udc(udc, sizeof udc)) {
		say("error No USB device port in this system.");
		return 1;
	}
	if (!build() || !put_in(GADGET, "UDC", udc)) {
		if (errno == EBUSY)
			say("error Another app uses the USB port.");
		else
			say("error USB setup: %s", strerror(errno));
		teardown();
		return 1;
	}
	if (!open_node(&functions[0]) || !open_node(&functions[1])) {
		say("error USB keyboard node: %s", strerror(errno));
		teardown();
		return 1;
	}
	snprintf(path, sizeof path, "/sys/class/udc/%s/state", udc);
	state = open(path, O_RDONLY | O_CLOEXEC);

	while (!stop) {
		struct pollfd p[4] = {
			{ .fd = 0, .events = POLLIN },
			{ .fd = state, .events = POLLPRI | POLLERR },
			{ .fd = functions[0].count ? functions[0].fd : -1, .events = POLLOUT },
			{ .fd = functions[1].count ? functions[1].fd : -1, .events = POLLOUT },
		};
		char now[32] = "";
		ssize_t n = pread(state, now, sizeof now - 1, 0);

		now[n > 0 ? n : 0] = 0;
		now[strcspn(now, "\n")] = 0;
		if (strcmp(now, last)) {
			strcpy(last, now);
			say("state %s", now);
		}
		if (poll(p, 4, -1) < 0 && errno != EINTR)
			break;
		if (p[0].revents) {
			uint8_t m[64];

			n = recv(0, m, sizeof m, MSG_DONTWAIT);
			if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
				break;
			if (n == 1 + KEYBOARD_REPORT && m[0] == 'K')
				enqueue(&functions[0], m + 1);
			else if (n == 1 + MOUSE_REPORT && m[0] == 'M')
				enqueue(&functions[1], m + 1);
		}
		flush(&functions[0]);
		flush(&functions[1]);
	}
	teardown();
	return 0;
}
