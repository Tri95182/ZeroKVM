/*
 * The part that needs root: a USB gadget with a keyboard and two mice, built
 * in configfs. It takes only reports, on the socket it got as stdin, and
 * takes the gadget down when that socket closes.
 *
 * As a USB monitor the gadget has one more function, FunctionFS. This part
 * says what the function looks like and hands its two files to the app. It
 * never reads what the computer sends there.
 */
#define _GNU_SOURCE
#include "hid.h"

#include <dirent.h>
#include <errno.h>
#include <endian.h>
#include <fcntl.h>
#include <linux/usb/functionfs.h>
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

/* A normal boot mouse, which says how far it moved. Some computers and BIOSes take only this. */
static const uint8_t move_desc[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03,
	0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x03,
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x03,
	0x81, 0x06, 0xc0, 0xc0,
};

#define FFS_DIR "/run/zerokvm-monitor"
#define FFS_NAME "zerokvm"
#define FFS_LINK GADGET "/configs/c.1/ffs." FFS_NAME
#define FFS_FUNCTION GADGET "/functions/ffs." FFS_NAME

#define FUNCTIONS 3
#define QUEUE 64
static struct function {
	const char *name, *subclass, *protocol;
	const uint8_t *desc;
	int desc_len, len, fd;
	uint8_t queue[QUEUE][KEYBOARD_REPORT];
	int count;
} functions[FUNCTIONS] = {
	{ .name = "keyboard", .subclass = "1", .protocol = "1", .desc = keyboard_desc,
	  .desc_len = sizeof keyboard_desc, .len = KEYBOARD_REPORT, .fd = -1 },
	{ .name = "mouse", .subclass = "0", .protocol = "0", .desc = mouse_desc,
	  .desc_len = sizeof mouse_desc, .len = MOUSE_REPORT, .fd = -1 },
	{ .name = "move", .subclass = "1", .protocol = "2", .desc = move_desc,
	  .desc_len = sizeof move_desc, .len = MOVE_REPORT, .fd = -1 },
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
	for (int i = 0; i < FUNCTIONS; i++) {
		if (functions[i].fd >= 0)
			close(functions[i].fd);
		functions[i].fd = -1;
		snprintf(p, sizeof p, GADGET "/configs/c.1/hid.%s", functions[i].name);
		unlink(p);
	}
	unlink(FFS_LINK);
	rmdir(GADGET "/configs/c.1/strings/0x409");
	rmdir(GADGET "/configs/c.1");
	for (int i = 0; i < FUNCTIONS; i++) {
		snprintf(p, sizeof p, GADGET "/functions/hid.%s", functions[i].name);
		rmdir(p);
	}
	/* The app may still hold its files: it lets go when it hears of this. */
	umount2(FFS_DIR, MNT_DETACH);
	rmdir(FFS_DIR);
	rmdir(FFS_FUNCTION);
	rmdir(GADGET "/strings/0x409");
	rmdir(GADGET);
}

/* The one interface of a DisplayLink monitor: picture data in, on endpoint 1. */
static bool describe_monitor(int ep0)
{
	struct __attribute__((packed)) {
		struct usb_functionfs_descs_head_v2 h;
		uint32_t fs_count, hs_count;
		struct __attribute__((packed)) {
			struct usb_interface_descriptor i;
			struct usb_endpoint_descriptor_no_audio e;
		} fs, hs;
	} d = {
		.h = {
			.magic = htole32(FUNCTIONFS_DESCRIPTORS_MAGIC_V2),
			.length = htole32(sizeof d),
			/* The driver asks the device, not this interface, so ask for all of it. */
			.flags = htole32(FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC |
					 FUNCTIONFS_ALL_CTRL_RECIP | FUNCTIONFS_CONFIG0_SETUP),
		},
		.fs_count = htole32(2),
		.hs_count = htole32(2),
		.fs = {
			.i = { .bLength = sizeof d.fs.i, .bDescriptorType = USB_DT_INTERFACE,
			       .bNumEndpoints = 1, .bInterfaceClass = USB_CLASS_VENDOR_SPEC,
			       .iInterface = 1 },
			.e = { .bLength = sizeof d.fs.e, .bDescriptorType = USB_DT_ENDPOINT,
			       .bEndpointAddress = 1 | USB_DIR_OUT, .bmAttributes = USB_ENDPOINT_XFER_BULK },
		},
	};
	struct __attribute__((packed)) {
		struct usb_functionfs_strings_head h;
		uint16_t lang;
		char text[sizeof "ZeroKVM"];
	} s = {
		.h = { .magic = htole32(FUNCTIONFS_STRINGS_MAGIC), .length = htole32(sizeof s),
		       .str_count = htole32(1), .lang_count = htole32(1) },
		.lang = htole16(0x409),
		.text = "ZeroKVM",
	};

	d.hs = d.fs;
	d.hs.e.wMaxPacketSize = htole16(512);
	return write(ep0, &d, sizeof d) == sizeof d && write(ep0, &s, sizeof s) == sizeof s;
}

static bool give_files(int ep0, int bulk)
{
	union { char buf[CMSG_SPACE(2 * sizeof(int))]; struct cmsghdr align; } u = { 0 };
	struct iovec v = { .iov_base = "monitor", .iov_len = 7 };
	struct msghdr m = {
		.msg_iov = &v, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof u.buf,
	};
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	int f[2] = { ep0, bulk };

	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof f);
	memcpy(CMSG_DATA(c), f, sizeof f);
	return sendmsg(0, &m, MSG_NOSIGNAL) == 7;
}

/* Before the others, so that it gets interface 0 and endpoint 1, where drivers look. */
static bool add_monitor(void)
{
	int ep0, bulk;
	bool ok;

	if (mkdir(FFS_FUNCTION, 0755) < 0 && errno != EEXIST)
		return false;
	if (!make_dir(FFS_DIR) ||
	    mount(FFS_NAME, FFS_DIR, "functionfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "mode=0500") < 0)
		return false;
	ep0 = open(FFS_DIR "/ep0", O_RDWR | O_CLOEXEC);
	ok = ep0 >= 0 && describe_monitor(ep0);
	bulk = ok ? open(FFS_DIR "/ep1", O_RDONLY | O_CLOEXEC) : -1;
	ok = bulk >= 0 && give_files(ep0, bulk) && symlink(FFS_FUNCTION, FFS_LINK) == 0;
	/* The app has its own copies: when it ends, so does the monitor. */
	if (bulk >= 0)
		close(bulk);
	if (ep0 >= 0)
		close(ep0);
	return ok;
}

static bool build(bool monitor)
{
	char dir[256], link[256], num[8];

	if (!make_dir(GADGET) ||
	    /* A DisplayLink driver looks for its own maker's number, and nothing else will do. */
	    !put_in(GADGET, "idVendor", monitor ? "0x17e9" : "0x1d6b") ||
	    !put_in(GADGET, "idProduct", monitor ? "0x4010" : "0x0104") ||
	    !put_in(GADGET, "bcdDevice", monitor ? "0x0130" : "0x0100") ||
	    !put_in(GADGET, "bcdUSB", "0x0200") || !make_dir(GADGET "/strings/0x409") ||
	    !put_in(GADGET "/strings/0x409", "manufacturer", "ZeroKVM") ||
	    !put_in(GADGET "/strings/0x409", "product",
		    monitor ? "ZeroKVM monitor" : "ZeroKVM keyboard and mouse") ||
	    !make_dir(GADGET "/configs/c.1") ||
	    /* Self-powered, and may wake the computer. */
	    !put_in(GADGET "/configs/c.1", "bmAttributes", "0xe0") ||
	    !put_in(GADGET "/configs/c.1", "MaxPower", "100") ||
	    !make_dir(GADGET "/configs/c.1/strings/0x409") ||
	    !put_in(GADGET "/configs/c.1/strings/0x409", "configuration", "Keyboard and mouse"))
		return false;
	if (monitor && !add_monitor())
		return false;
	for (int i = 0; i < FUNCTIONS; i++) {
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
	/* The other mouse's steps add up instead, while there is room in a byte. */
	if (f == &functions[2] && f->count) {
		uint8_t *last = f->queue[f->count - 1];
		int s[3];
		bool fits = last[0] == r[0];

		for (int i = 0; i < 3; i++) {
			s[i] = (int8_t)last[i + 1] + (int8_t)r[i + 1];
			fits &= s[i] >= -127 && s[i] <= 127;
		}
		if (fits) {
			for (int i = 0; i < 3; i++)
				last[i + 1] = s[i];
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

int usb_helper_main(bool monitor)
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
	if (!build(monitor) || !put_in(GADGET, "UDC", udc)) {
		if (errno == ENODEV && monitor)
			say("error This system can't be a USB monitor.");
		else if (errno == EBUSY)
			say("error Another app uses the USB port.");
		else
			say("error USB setup: %s", strerror(errno));
		teardown();
		return 1;
	}
	if (!open_node(&functions[0]) || !open_node(&functions[1]) || !open_node(&functions[2])) {
		say("error USB keyboard node: %s", strerror(errno));
		teardown();
		return 1;
	}
	snprintf(path, sizeof path, "/sys/class/udc/%s/state", udc);
	state = open(path, O_RDONLY | O_CLOEXEC);

	while (!stop) {
		struct pollfd p[5] = {
			{ .fd = 0, .events = POLLIN },
			{ .fd = state, .events = POLLPRI | POLLERR },
			{ .fd = functions[0].count ? functions[0].fd : -1, .events = POLLOUT },
			{ .fd = functions[1].count ? functions[1].fd : -1, .events = POLLOUT },
			{ .fd = functions[2].count ? functions[2].fd : -1, .events = POLLOUT },
		};
		char now[32] = "";
		ssize_t n = pread(state, now, sizeof now - 1, 0);

		now[n > 0 ? n : 0] = 0;
		now[strcspn(now, "\n")] = 0;
		if (strcmp(now, last)) {
			strcpy(last, now);
			say("state %s", now);
		}
		if (poll(p, 5, -1) < 0 && errno != EINTR)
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
			else if (n == 1 + MOVE_REPORT && m[0] == 'R')
				enqueue(&functions[2], m + 1);
		}
		for (int i = 0; i < FUNCTIONS; i++)
			flush(&functions[i]);
	}
	teardown();
	return 0;
}
