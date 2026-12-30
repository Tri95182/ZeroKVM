#define _GNU_SOURCE
#include "hid.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>

#define CTRL 0x01
#define SHIFT 0x02
#define ALT 0x04
#define SUPER 0x08
#define FN_KEY KEY_DVD		/* what the CardputerZero's Fn sends */

/* evdev code to USB usage, US layout. */
static const uint8_t usage_of[128] = {
	[KEY_A] = 4, [KEY_B] = 5, [KEY_C] = 6, [KEY_D] = 7, [KEY_E] = 8, [KEY_F] = 9, [KEY_G] = 10,
	[KEY_H] = 11, [KEY_I] = 12, [KEY_J] = 13, [KEY_K] = 14, [KEY_L] = 15, [KEY_M] = 16,
	[KEY_N] = 17, [KEY_O] = 18, [KEY_P] = 19, [KEY_Q] = 20, [KEY_R] = 21, [KEY_S] = 22,
	[KEY_T] = 23, [KEY_U] = 24, [KEY_V] = 25, [KEY_W] = 26, [KEY_X] = 27, [KEY_Y] = 28,
	[KEY_Z] = 29, [KEY_1] = 30, [KEY_2] = 31, [KEY_3] = 32, [KEY_4] = 33, [KEY_5] = 34,
	[KEY_6] = 35, [KEY_7] = 36, [KEY_8] = 37, [KEY_9] = 38, [KEY_0] = 39, [KEY_ENTER] = 40,
	[KEY_ESC] = 41, [KEY_BACKSPACE] = 42, [KEY_TAB] = 43, [KEY_SPACE] = 44, [KEY_MINUS] = 45,
	[KEY_EQUAL] = 46, [KEY_CAPSLOCK] = 57, [KEY_F1] = 58, [KEY_F2] = 59, [KEY_F3] = 60,
	[KEY_F4] = 61, [KEY_F5] = 62, [KEY_F6] = 63, [KEY_F7] = 64, [KEY_F8] = 65, [KEY_F9] = 66,
	[KEY_F10] = 67, [KEY_F11] = 68, [KEY_F12] = 69, [KEY_INSERT] = 73, [KEY_HOME] = 74,
	[KEY_PAGEUP] = 75, [KEY_DELETE] = 76, [KEY_END] = 77, [KEY_PAGEDOWN] = 78, [KEY_RIGHT] = 79,
	[KEY_LEFT] = 80, [KEY_DOWN] = 81, [KEY_UP] = 82,
};

/* Where each symbol sits on a US keyboard. */
static const struct { char plain, shifted; uint8_t usage; } symbols[] = {
	{ '1', '!', 30 }, { '2', '@', 31 }, { '3', '#', 32 }, { '4', '$', 33 }, { '5', '%', 34 },
	{ '6', '^', 35 }, { '7', '&', 36 }, { '8', '*', 37 }, { '9', '(', 38 }, { '0', ')', 39 },
	{ '-', '_', 45 }, { '=', '+', 46 }, { '[', '{', 47 }, { ']', '}', 48 }, { '\\', '|', 49 },
	{ ';', ':', 51 }, { '\'', '"', 52 }, { '`', '~', 53 }, { ',', '<', 54 }, { '.', '>', 55 },
	{ '/', '?', 56 }, { ' ', 0, 44 },
};

/*
 * With Sym held, the keyboard driver sends codes of its own, which M5's
 * keymap file ties to characters. This is that file's content, used when
 * the file can't be read.
 */
static const struct { uint16_t code; char ch; } sym_default[] = {
	{ 26, '!' }, { 27, '@' }, { 39, '#' }, { 40, '$' }, { 41, '%' }, { 43, '^' }, { 51, '&' },
	{ 52, '*' }, { 53, '(' }, { 94, ')' }, { 55, '~' }, { 69, '`' }, { 70, '_' }, { 71, '-' },
	{ 72, '+' }, { 73, '=' }, { 74, '[' }, { 75, ']' }, { 76, '{' }, { 77, '}' }, { 79, ';' },
	{ 80, ':' }, { 81, '\'' }, { 82, '"' }, { 83, '<' }, { 85, '>' }, { 86, '\\' }, { 89, '|' },
	{ 90, ',' }, { 91, '.' }, { 92, '/' }, { 93, '?' },
};

static const struct { const char *name; char ch; } sym_names[] = {
	{ "exclam", '!' }, { "at", '@' }, { "numbersign", '#' }, { "dollar", '$' }, { "percent", '%' },
	{ "asciicircum", '^' }, { "ampersand", '&' }, { "asterisk", '*' }, { "parenleft", '(' },
	{ "parenright", ')' }, { "asciitilde", '~' }, { "grave", '`' }, { "underscore", '_' },
	{ "minus", '-' }, { "plus", '+' }, { "equal", '=' }, { "bracketleft", '[' },
	{ "bracketright", ']' }, { "braceleft", '{' }, { "braceright", '}' }, { "semicolon", ';' },
	{ "colon", ':' }, { "apostrophe", '\'' }, { "quotedbl", '"' }, { "less", '<' },
	{ "greater", '>' }, { "backslash", '\\' }, { "bar", '|' }, { "comma", ',' }, { "period", '.' },
	{ "slash", '/' }, { "question", '?' }, { "space", ' ' },
};

static void load_sym(struct hid *h)
{
	const char *path = getenv("APPLAUNCH_LINUX_KEYBOARD_MAP");
	char line[128], name[32];
	unsigned code;
	FILE *f = fopen(path && *path ? path : "/usr/share/keymaps/tca8418_keypad_m5stack_keymap.map", "re");

	h->nsym = 0;
	while (f && h->nsym < 64 && fgets(line, sizeof line, f)) {
		char ch = 0;

		if (sscanf(line, " keycode %u = %31s", &code, name) != 2 || code > 0x2ff)
			continue;
		for (unsigned i = 0; i < sizeof sym_names / sizeof *sym_names; i++)
			if (!strcmp(name, sym_names[i].name))
				ch = sym_names[i].ch;
		if (!ch && name[0] && !name[1])
			ch = name[0];
		if (ch) {
			h->sym[h->nsym].code = code;
			h->sym[h->nsym++].ch = ch;
		}
	}
	if (f)
		fclose(f);
	if (h->nsym)
		return;
	for (unsigned i = 0; i < sizeof sym_default / sizeof *sym_default; i++) {
		h->sym[h->nsym].code = sym_default[i].code;
		h->sym[h->nsym++].ch = sym_default[i].ch;
	}
}

static uint8_t usage_for(const struct hid *h, int code, bool *shift)
{
	*shift = false;
	for (int i = 0; i < h->nsym; i++) {
		if (h->sym[i].code != code)
			continue;
		for (unsigned k = 0; k < sizeof symbols / sizeof *symbols; k++) {
			if (h->sym[i].ch == symbols[k].plain)
				return symbols[k].usage;
			if (h->sym[i].ch == symbols[k].shifted) {
				*shift = true;
				return symbols[k].usage;
			}
		}
	}
	return code >= 0 && code < 128 ? usage_of[code] : 0;
}

enum hid_state hid_state(const struct hid *h)
{
	if (!h->bt)
		return h->state;
	switch (h->bt->state) {
	case BT_READY: case BT_CONNECTED: return HID_READY;
	case BT_OFF: return HID_OFF;
	case BT_STARTING: return HID_STARTING;
	case BT_IDLE: case BT_WAITING: case BT_PAIRING: return HID_NO_CABLE;
	default: return HID_FAILED;
	}
}

static void put(struct hid *h, const uint8_t *msg, int n)
{
	if (h->bt) {
		bt_report(h->bt, msg, n);
		return;
	}
	if (h->fd >= 0 && h->state >= HID_ASLEEP)
		(void)!send(h->fd, msg, n, MSG_NOSIGNAL | MSG_DONTWAIT);
}

static void send_keys(struct hid *h)
{
	uint8_t m[1 + KEYBOARD_REPORT] = { 'K', h->mods | h->latched };

	for (int i = 0, n = 3; i < 6; i++) {
		if (!h->held[i].usage)
			continue;
		m[n++] = h->held[i].usage;
		if (h->held[i].shift)
			m[1] |= SHIFT;
	}
	put(h, m, sizeof m);
}

static void send_mouse(struct hid *h, double x, double y, int wheel)
{
	static uint16_t px, py;		/* a button change stays where the pointer is */
	uint8_t m[1 + MOUSE_REPORT];

	if (x >= 0) {
		px = x * 32767;
		py = y * 32767;
	}
	m[0] = 'M';
	m[1] = h->buttons;
	m[2] = px & 255;
	m[3] = px >> 8;
	m[4] = py & 255;
	m[5] = py >> 8;
	m[6] = wheel;
	h->moving = false;
	put(h, m, sizeof m);
}

void hid_move(struct hid *h, int dx, int dy, int wheel)
{
	const uint8_t m[1 + MOVE_REPORT] = { 'R', h->buttons, dx, dy, wheel };

	h->moving = true;
	put(h, m, sizeof m);
}

void hid_mouse(struct hid *h, double x, double y, int wheel)
{
	send_mouse(h, x < 0 ? 0 : x > 1 ? 1 : x, y < 0 ? 0 : y > 1 ? 1 : y, wheel);
}

void hid_key(struct hid *h, int code, bool down)
{
	uint8_t mod = 0, usage;
	bool shift;

	switch (code) {
	case FN_KEY:
	case KEY_FN:
		h->fn = down;
		return;
	case KEY_LEFTCTRL: case KEY_RIGHTCTRL: mod = CTRL; break;
	case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT: mod = SHIFT; break;
	case KEY_LEFTMETA: case KEY_RIGHTMETA: mod = SUPER; break;
	case KEY_LEFTALT: case KEY_RIGHTALT:
		/*
		 * The keyboard has no Super key. Fn+Alt holds it for the next
		 * key; pressed twice, it goes by itself.
		 */
		if (down && h->fn) {
			h->alt_as_super = true;
			if (h->latched) {
				send_keys(h);
				h->latched = 0;
				send_keys(h);
			} else {
				h->latched = SUPER;
			}
			return;
		}
		if (!down && h->alt_as_super) {
			h->alt_as_super = false;
			return;
		}
		mod = ALT;
		break;
	}
	if (mod) {
		h->mods = down ? h->mods | mod : h->mods & ~mod;
		send_keys(h);
		return;
	}
	if (!down) {
		for (int i = 0; i < 6; i++)
			if (h->held[i].usage && h->held[i].code == code) {
				h->held[i].usage = 0;
				h->latched = 0;
				send_keys(h);
			}
		return;
	}
	usage = usage_for(h, code, &shift);
	if (!usage)
		return;
	for (int i = 0; i < 6; i++)
		if (!h->held[i].usage) {
			h->held[i].code = code;
			h->held[i].usage = usage;
			h->held[i].shift = shift;
			send_keys(h);
			return;
		}
}

void hid_usage(struct hid *h, int usage, bool down)
{
	int code = 0x10000 + usage;	/* apart from the codes of the device's own keys */

	if (usage >= 224 && usage <= 231) {
		uint8_t bit = 1 << (usage - 224);

		h->mods = down ? h->mods | bit : h->mods & ~bit;
		send_keys(h);
		return;
	}
	if (usage < 4 || usage > 0x65)		/* all the keyboard's description allows */
		return;
	for (int i = 0; i < 6; i++)
		if (h->held[i].usage && h->held[i].code == code) {
			if (!down) {
				h->held[i].usage = 0;
				send_keys(h);
			}
			return;
		}
	for (int i = 0; down && i < 6; i++)
		if (!h->held[i].usage) {
			h->held[i].code = code;
			h->held[i].usage = usage;
			h->held[i].shift = false;
			send_keys(h);
			return;
		}
}

void hid_ctrl_alt_del(struct hid *h)
{
	const uint8_t down[1 + KEYBOARD_REPORT] = { 'K', CTRL | ALT, 0, 76 };

	put(h, down, sizeof down);
	send_keys(h);
}

void hid_release(struct hid *h)
{
	bool pressed = h->buttons;

	h->mods = h->latched = h->buttons = 0;
	h->fn = h->alt_as_super = false;
	memset(h->held, 0, sizeof h->held);
	send_keys(h);
	if (pressed && h->moving)
		hid_move(h, 0, 0, 0);
	else if (pressed)
		send_mouse(h, -1, -1, 0);
}

/* --- the helper ----------------------------------------------------------- */

void hid_init(struct hid *h)
{
	*h = (struct hid){ .fd = -1, .ep0 = -1, .bulk = -1 };
	load_sym(h);
}

void hid_reap(struct hid *h)
{
	if (h->child > 0 && waitpid(h->child, NULL, WNOHANG) != 0)
		h->child = 0;
}

static void drop_files(struct hid *h)
{
	if (h->ep0 >= 0)
		close(h->ep0);
	if (h->bulk >= 0)
		close(h->bulk);
	h->ep0 = h->bulk = -1;
}

/* Give the last helper time to take its device down: there is one USB port. */
static void wait_for_child(struct hid *h)
{
	for (int i = 0; h->child > 0 && i < 150; i++) {
		hid_reap(h);
		if (h->child)
			usleep(10000);
	}
	h->child = 0;
}

void hid_start(struct hid *h, bool monitor)
{
	char self[256];
	int s[2];
	ssize_t n;

	if (h->fd >= 0 && h->monitor == monitor)
		return;
	hid_stop(h);
	wait_for_child(h);
	h->monitor = monitor;
	h->error[0] = 0;
	h->state = HID_FAILED;
	n = readlink("/proc/self/exe", self, sizeof self - 1);
	if (n <= 0 || socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, s) < 0) {
		snprintf(h->error, sizeof h->error, "%s", strerror(errno));
		return;
	}
	self[n] = 0;
	h->child = fork();
	if (h->child == 0) {
		sigset_t none;

		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		dup2(s[1], 0);
		dup2(2, 1);
		if (geteuid() == 0)
			execl(self, self, "--usb-helper", monitor ? "monitor" : NULL, (char *)NULL);
		else
			execlp("sudo", "sudo", "-n", "--", self, "--usb-helper",
			       monitor ? "monitor" : NULL, (char *)NULL);
		_exit(127);
	}
	close(s[1]);
	if (h->child < 0) {
		close(s[0]);
		snprintf(h->error, sizeof h->error, "%s", strerror(errno));
		return;
	}
	h->fd = s[0];
	h->state = HID_STARTING;
}

void hid_stop(struct hid *h)
{
	if (h->fd < 0)
		return;
	hid_release(h);
	close(h->fd);
	h->fd = -1;
	h->state = HID_OFF;
	drop_files(h);
	/* It takes the gadget down and exits by itself. */
	hid_reap(h);
}

/* The USB hub is there only while the side switch is on Host. */
bool hid_switch_on_host(void)
{
	return access("/sys/bus/usb/devices/1-1", F_OK) == 0 && !getenv("ZEROKVM_IGNORE_HUB");
}

bool hid_tick(struct hid *h)
{
	enum hid_state was = h->state;

	if (h->state == HID_NO_CABLE && hid_switch_on_host())
		h->state = HID_HOST_SWITCH;
	else if (h->state == HID_HOST_SWITCH && !hid_switch_on_host())
		h->state = HID_NO_CABLE;
	return h->state != was;
}

/* A message, and the monitor's two files if they came with it. */
static ssize_t receive(struct hid *h, char *m, size_t size)
{
	union { char buf[CMSG_SPACE(2 * sizeof(int))]; struct cmsghdr align; } u;
	struct iovec v = { .iov_base = m, .iov_len = size };
	struct msghdr msg = {
		.msg_iov = &v, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof u.buf,
	};
	ssize_t n = recvmsg(h->fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	struct cmsghdr *c = n > 0 ? CMSG_FIRSTHDR(&msg) : NULL;

	if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
	    c->cmsg_len == CMSG_LEN(2 * sizeof(int))) {
		int f[2];

		memcpy(f, CMSG_DATA(c), sizeof f);
		drop_files(h);
		h->ep0 = f[0];
		h->bulk = f[1];
	}
	return n;
}

bool hid_ready(struct hid *h)
{
	enum hid_state was = h->state;
	char m[128];
	ssize_t n;

	while (h->fd >= 0) {
		n = receive(h, m, sizeof m - 1);
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			break;
		if (n <= 0) {
			close(h->fd);
			h->fd = -1;
			drop_files(h);
			hid_reap(h);
			h->state = HID_FAILED;
			if (!h->error[0])
				snprintf(h->error, sizeof h->error, "%s", was == HID_STARTING ?
					 "Root access was refused." : "The USB helper stopped.");
			break;
		}
		m[n] = 0;
		if (!strncmp(m, "error ", 6))
			snprintf(h->error, sizeof h->error, "%.79s", m + 6);
		else if (!strcmp(m, "state configured"))
			h->state = HID_READY;
		else if (!strcmp(m, "state suspended"))
			h->state = HID_ASLEEP;
		else if (!strncmp(m, "state ", 6))
			h->state = hid_switch_on_host() ? HID_HOST_SWITCH : HID_NO_CABLE;
	}
	return h->state != was || h->ep0 >= 0;
}
