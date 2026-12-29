/*
 * ZeroKVM: a pocket KVM. The computer's picture comes in through an
 * HDMI-to-CSI adapter; the CardputerZero's keyboard goes out over USB.
 */
#include "capture.h"
#include "draw.h"
#include "edid.h"
#include "hid.h"
#include "platform.h"
#include "png.h"
#include "scale.h"

#include <errno.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BAR_MS 4000	/* how long the bars stay after a key */
#define NOTE_MS 2500

static const uint16_t WHITE = RGB(240, 240, 240), GREY = RGB(150, 155, 165), DARK = RGB(14, 16, 22),
	ACCENT = RGB(90, 200, 250), GOOD = RGB(90, 220, 120), WARN = RGB(255, 190, 80), SELECT = RGB(30, 70, 110);
static const int RATES[] = { 10, 20, 30, 50 };

enum page { PAGE_VIEW, PAGE_MENU, PAGE_HELP };
enum row { ROW_MODE, ROW_RATE, ROW_AWAKE, ROW_CAD, ROW_SAVE, ROW_HELP, ROW_QUIT, ROWS };
/* Where the keys go. */
enum control { VIEW, TYPE, MOUSE };

static struct {
	struct capture cap;
	struct panel panel;
	struct hid hid;
	enum control control;
	bool fn;
	/* the pointer, 0 to 1 across the computer's screen */
	double mx, my;
	int hold_x, hold_y;		/* pointer keys held: -1, 0, 1 */
	int64_t move_start, move_last;
	int kb, link;
	bool running, paused, dirty, awake_sent;
	enum page page;
	int row;
	int menu_mode;			/* the mode picked in the menu, used once it closes */
	/* the view: zoom step and its centre, 0 to 1 across the picture */
	int zoom;
	double cx, cy;
	struct frame frozen;		/* a copy, when data is set */
	int64_t bar_until, note_until, last_draw;
	char note[48];
	/* settings */
	int preset, rate;
	bool awake;
	/* figures */
	bool stats;
	int drawn, fps;
	unsigned long fps_frames;
	int64_t fps_since;
	double scale_ms;
	uint16_t canvas[SCREEN_W * SCREEN_H];
} app;

/* --- settings ------------------------------------------------------------- */

static bool settings_path(char *out, size_t n, bool make)
{
	const char *home = getenv("HOME");

	if (!home || !*home)
		return false;
	if (make) {
		snprintf(out, n, "%s/.config", home);
		mkdir(out, 0755);
		snprintf(out, n, "%s/.config/zerokvm", home);
		mkdir(out, 0755);
	}
	return snprintf(out, n, "%s/.config/zerokvm/settings", home) < (int)n;
}

static void load_settings(void)
{
	char path[256], key[32];
	int v;
	FILE *f;

	app.preset = 0;
	app.rate = 2;
	app.awake = true;
	if (!settings_path(path, sizeof path, false) || !(f = fopen(path, "re")))
		return;
	while (fscanf(f, " %31[^= \n]=%d", key, &v) == 2) {
		if (!strcmp(key, "mode") && v >= 0 && v < EDID_MODES)
			app.preset = v;
		else if (!strcmp(key, "rate") && v >= 0 && v < 4)
			app.rate = v;
		else if (!strcmp(key, "awake"))
			app.awake = v;
	}
	fclose(f);
}

static void save_settings(void)
{
	char path[256], tmp[264];
	FILE *f;

	if (!settings_path(path, sizeof path, true))
		return;
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	f = fopen(tmp, "we");
	if (!f)
		return;
	fprintf(f, "version=1\nmode=%d\nrate=%d\nawake=%d\n", app.preset, app.rate, app.awake);
	if (fclose(f) == 0)
		rename(tmp, path);
}

/* --- the view ------------------------------------------------------------- */

/*
 * Zoom steps, as source pixels per screen pixel: the whole picture, the
 * screen filled, then 3, 2, 1 (sharp) and 1/2, leaving out any that would
 * be no closer than filling the screen.
 */
static int zoom_steps(const struct frame *f, double out[6])
{
	static const double close[] = { 3, 2, 1, 0.5 };
	double rx = (double)f->w / SCREEN_W, ry = (double)f->h / SCREEN_H;
	double fit = rx > ry ? rx : ry, full = rx > ry ? ry : rx;
	int n = 0;

	out[n++] = fit;
	if (fit - full > 0.001)
		out[n++] = full;
	for (int i = 0; i < 4; i++)
		if (close[i] < full * 0.9)
			out[n++] = close[i];
	return n;
}

static double clampd(double v, double lo, double hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static struct view current_view(const struct frame *f)
{
	double steps[6], r;
	int n = zoom_steps(f, steps);
	struct view v;

	if (app.zoom >= n)
		app.zoom = n - 1;
	r = steps[app.zoom];
	v.sw = SCREEN_W * r < f->w ? SCREEN_W * r : f->w;
	v.sh = SCREEN_H * r < f->h ? SCREEN_H * r : f->h;
	v.dw = (int)(v.sw / r + 0.5);
	v.dh = (int)(v.sh / r + 0.5);
	/* Whole source pixels, or text at 1:1 would blur. */
	v.sx = (int)clampd(app.cx * f->w - v.sw / 2, 0, f->w - v.sw);
	v.sy = (int)clampd(app.cy * f->h - v.sh / 2, 0, f->h - v.sh);
	v.dx = (SCREEN_W - v.dw) / 2;
	v.dy = (SCREEN_H - v.dh) / 2;
	return v;
}

static const struct frame *shown_frame(void)
{
	return app.frozen.data ? &app.frozen : cap_frame(&app.cap);
}

static void pan(int dx, int dy)
{
	const struct frame *f = shown_frame();
	struct view v;

	if (!f)
		return;
	v = current_view(f);
	/* From where the view is, so a key at an edge answers at once on the way back. */
	app.cx = (v.sx + v.sw / 2 + dx * v.sw / 5) / f->w;
	app.cy = (v.sy + v.sh / 2 + dy * v.sh / 5) / f->h;
	v = current_view(f);
	app.cx = (v.sx + v.sw / 2) / f->w;
	app.cy = (v.sy + v.sh / 2) / f->h;
}

/* Move the view just enough to keep the pointer off its edge. */
static void follow_pointer(void)
{
	const struct frame *f = shown_frame();
	struct view v;
	double x, y, mw, mh;

	if (!f)
		return;
	v = current_view(f);
	x = app.mx * f->w;
	y = app.my * f->h;
	mw = v.sw / 6;
	mh = v.sh / 6;
	if (x < v.sx + mw)
		app.cx = (x - mw + v.sw / 2) / f->w;
	else if (x > v.sx + v.sw - mw)
		app.cx = (x + mw - v.sw / 2) / f->w;
	if (y < v.sy + mh)
		app.cy = (y - mh + v.sh / 2) / f->h;
	else if (y > v.sy + v.sh - mh)
		app.cy = (y + mh - v.sh / 2) / f->h;
	app.cx = clampd(app.cx, v.sw / 2 / f->w, 1 - v.sw / 2 / f->w);
	app.cy = clampd(app.cy, v.sh / 2 / f->h, 1 - v.sh / 2 / f->h);
}

static void note(const char *s)
{
	snprintf(app.note, sizeof app.note, "%s", s);
	app.note_until = now_ms() + NOTE_MS;
}

static void unfreeze(void)
{
	free((void *)app.frozen.data);
	app.frozen.data = NULL;
}

static void freeze(void)
{
	const struct frame *f;
	uint8_t *copy;

	if (app.frozen.data) {
		unfreeze();
		return;
	}
	f = cap_frame(&app.cap);
	copy = f ? malloc((size_t)f->stride * f->h) : NULL;
	if (!copy)
		return;
	memcpy(copy, f->data, (size_t)f->stride * f->h);
	app.frozen = *f;
	app.frozen.data = copy;
	app.frozen.slow_reads = false;
}

static void save_picture(void)
{
	const struct frame *f = shown_frame();
	const char *home = getenv("HOME");
	char path[300], msg[48];
	time_t t = time(NULL);
	size_t n;

	if (!f || !home) {
		note("No picture to save");
		return;
	}
	snprintf(path, sizeof path, "%s/Pictures", home);
	mkdir(path, 0755);
	n = strlen(path);
	strftime(path + n, sizeof path - n, "/hdmi-%Y%m%d-%H%M%S.png", localtime(&t));
	if (png_save(path, f))
		snprintf(msg, sizeof msg, "Saved in Pictures: %s", strrchr(path, '-') - 13);
	else
		snprintf(msg, sizeof msg, "Not saved: %s", strerror(errno));
	note(msg);
}

/* --- drawing -------------------------------------------------------------- */

static void draw_status(uint16_t *c)
{
	const struct capture *cap = &app.cap;
	const char *title = "", *a = "", *b = "", *d = "";
	uint16_t col = WHITE;
	char buf[64];

	fill(c, 0, 0, SCREEN_W, SCREEN_H, DARK);
	switch (cap->state) {
	case CAP_NO_DEVICE:
		title = "No HDMI adapter";
		col = WARN;
		switch (cap->hint) {
		case HINT_CAMERA_MODE:
		case HINT_NONE:
			a = "The camera port isn't set up for HDMI.";
			b = "In the Terminal, run this and restart:";
			d = "sudo zerokvm-setup on";
			break;
		case HINT_CHIP_SILENT:
			a = "The port is set up, but the adapter";
			b = "doesn't answer. Power off, then check";
			d = "both ends of the ribbon cable.";
			break;
		case HINT_MEDIA_CONTROLLER:
			a = "The driver is in media-controller mode.";
			b = "In the Terminal, run this and restart:";
			d = "sudo zerokvm-setup on";
			break;
		}
		break;
	case CAP_NO_CABLE:
		title = "Plug in an HDMI cable";
		a = "The adapter is ready.";
		break;
	case CAP_NO_SIGNAL:
		title = "Waiting for a picture";
		a = "The computer may be asleep, or still";
		b = "finding this screen. Wake it up, or";
		d = "choose this display on it.";
		break;
	case CAP_UNSUPPORTED:
		title = "Can't show this mode";
		col = WARN;
		if (cap->w > 0) {
			snprintf(buf, sizeof buf, "The computer sends %dx%d.", cap->w, cap->h);
			a = buf;
		} else {
			a = "The computer sends a mode that is too big.";
		}
		b = "Set it to 1280x720 at 60 Hz.";
		break;
	case CAP_NO_FRAMES:
		title = "Signal, but no picture";
		col = WARN;
		snprintf(buf, sizeof buf, "The computer sends %dx%d at %.0f Hz.", cap->w, cap->h, cap->hz);
		a = buf;
		b = "If that is over 1080p at 50 Hz, lower it.";
		d = "If not, check the ribbon cable.";
		break;
	case CAP_FAILED:
		title = "Capture failed";
		col = WARN;
		a = cap->error;
		b = "Trying again.";
		break;
	case CAP_STREAMING:
		title = "Starting";
		break;
	}
	text_mid(c, SCREEN_W / 2, 32, BIG, title, col);
	text_mid(c, SCREEN_W / 2, 64, SMALL, a, WHITE);
	text_mid(c, SCREEN_W / 2, 80, SMALL, b, WHITE);
	text_mid(c, SCREEN_W / 2, 96, SMALL, d, !strncmp(d, "sudo", 4) ? ACCENT : WHITE);
}

static void draw_chips(uint16_t *c, const char *const label[5])
{
	/* Centred over the keys 4 to 8, which sit right under the screen. */
	static const int x[5] = { 49, 105, 161, 217, 273 };

	shade(c, 0, SCREEN_H - 15, SCREEN_W, 15);
	for (int i = 0; i < 5; i++)
		if (label[i])
			text_mid(c, x[i], SCREEN_H - 13, SMALL, label[i], WHITE);
}

static const char *hid_words(uint16_t *col)
{
	*col = WARN;
	switch (app.hid.state) {
	case HID_READY: *col = GOOD; return "USB connected";
	case HID_ASLEEP: return "Asleep: press a key";
	case HID_STARTING: return "Asking for root";
	case HID_HOST_SWITCH: return "Set side switch to Slave";
	case HID_NO_CABLE: return "Plug USB into right port";
	case HID_FAILED: return app.hid.error;
	default: return "USB off";
	}
}

/* What typing and pointing need on top of the picture. Always there in those modes. */
static void draw_control(uint16_t *c, const struct frame *f, const struct view *v)
{
	uint16_t col;
	const char *s = hid_words(&col);

	outline(c, 0, 0, SCREEN_W, SCREEN_H, col);
	if (app.hid.state != HID_READY) {
		int w = text_width(SMALL, s) + 12;

		fill(c, (SCREEN_W - w) / 2, 18, w, 16, DARK);
		text_mid(c, SCREEN_W / 2, 20, SMALL, s, col);
	}
	if (app.control == MOUSE && f) {
		/* A ring around the pointer: at this size the computer's own is a few pixels. */
		int x = v->dx + (int)((app.mx * f->w - v->sx) * v->dw / v->sw);
		int y = v->dy + (int)((app.my * f->h - v->sy) * v->dh / v->sh);

		outline(c, x - 6, y - 6, 13, 13, DARK);
		outline(c, x - 5, y - 5, 11, 11, app.hid.buttons ? WARN : ACCENT);
	}
}

static const char *zoom_words(const struct frame *f)
{
	double steps[6];

	zoom_steps(f, steps);
	return app.zoom == 0 ? "whole" : steps[app.zoom] == 3 ? "1/3" : steps[app.zoom] == 2 ? "1/2" :
		steps[app.zoom] == 1 ? "1:1" : steps[app.zoom] == 0.5 ? "2x" : "filled";
}

static void draw_bars(uint16_t *c, const struct frame *f, const struct view *v)
{
	static const char *const view[5] = { "Type", "Zoom -", "Mouse", "Zoom +", "Menu" };
	static const char *const mouse[5] = { "Type", "Zoom -", "View", "Zoom +", "Menu" };
	char s[64];

	shade(c, 0, 0, SCREEN_W, 15);
	snprintf(s, sizeof s, "%dx%d %.0fHz", f->w, f->h, app.cap.hz);
	text(c, 4, 1, SMALL, s, WHITE);
	text_mid(c, 175, 1, SMALL, app.frozen.data ? "frozen" : zoom_words(f), app.frozen.data ? WARN : ACCENT);
	snprintf(s, sizeof s, "%d fps", app.fps);
	text(c, SCREEN_W - 4 - text_width(SMALL, s), 1, SMALL, s, GREY);
	if (app.control == TYPE) {
		shade(c, 0, SCREEN_H - 15, SCREEN_W, 15);
		text_mid(c, SCREEN_W / 2, SCREEN_H - 13, SMALL,
			 "Keys go to the computer. Fn+Space: mouse, view", WHITE);
	} else {
		draw_chips(c, app.control == MOUSE ? mouse : view);
	}
	if (app.zoom > 0) {
		/* Where the view is in the whole picture. */
		int mw = 48, mh = 48 * f->h / f->w, mx = SCREEN_W - mw - 4, my = 19;

		shade(c, mx, my, mw, mh);
		outline(c, mx, my, mw, mh, GREY);
		outline(c, mx + v->sx * mw / f->w, my + v->sy * mh / f->h,
			v->sw * mw / f->w + 0.5, v->sh * mh / f->h + 0.5, ACCENT);
	}
}

static void draw_menu(uint16_t *c)
{
	static const char *const names[ROWS] = {
		"Ask computer for", "Frames a second", "Keep screen on", "Send Ctrl+Alt+Del",
		"Save picture", "Keys", "Quit",
	};

	shade(c, 0, 0, SCREEN_W, SCREEN_H);
	fill(c, 24, 4, 272, 148, DARK);
	outline(c, 24, 4, 272, 148, GREY);
	for (int i = 0; i < ROWS; i++) {
		int y = 7 + i * 20;
		char v[32] = "";

		if (i == ROW_MODE)
			snprintf(v, sizeof v, "< %s %dHz >", edid_modes[app.menu_mode].label,
				 edid_modes[app.menu_mode].hz);
		else if (i == ROW_RATE)
			snprintf(v, sizeof v, "< %d >", RATES[app.rate]);
		else if (i == ROW_AWAKE)
			strcpy(v, app.awake ? "< yes >" : "< no >");
		if (i == app.row)
			fill(c, 26, y, 268, 19, SELECT);
		text(c, 32, y + 1, BIG, names[i], WHITE);
		text(c, 288 - text_width(SMALL, v), y + 3, SMALL, v, ACCENT);
	}
	draw_chips(c, (const char *const[5]){ "Back", "<", "Select", ">", "Close" });
}

static void draw_help(uint16_t *c)
{
	static const char *const lines[][2] = {
		{ "Fn+Space", "next: view, type, mouse" },
		{ "4 6", "type, mouse" },
		{ "5 7", "zoom out, zoom in" },
		{ "F Z X C, arrows", "look around, move mouse" },
		{ "Enter Bksp P R V", "mouse: left right middle, scroll" },
		{ "W, Space", "view: whole picture, freeze" },
		{ "S, Enter", "view: save picture, bars" },
		{ "Fn+Alt, then key", "type: Windows or Cmd key" },
		{ "8, H, Esc", "menu, this page, back or quit" },
	};

	fill(c, 0, 0, SCREEN_W, SCREEN_H, DARK);
	text(c, 8, 5, BIG, "Keys", WHITE);
	for (unsigned i = 0; i < sizeof lines / sizeof *lines; i++) {
		text(c, 8, 27 + i * 15, SMALL, lines[i][0], ACCENT);
		text(c, 118, 27 + i * 15, SMALL, lines[i][1], WHITE);
	}
}

static void draw(void)
{
	uint16_t *c = app.canvas;
	int64_t t = now_ms();
	const struct frame *f = app.page == PAGE_HELP ? NULL : shown_frame();

	if (app.page == PAGE_HELP) {
		draw_help(c);
	} else if (f) {
		struct view v = current_view(f);
		struct timespec a, b;

		if (v.dw < SCREEN_W || v.dh < SCREEN_H)
			memset(c, 0, sizeof app.canvas);
		clock_gettime(CLOCK_MONOTONIC, &a);
		scale_frame(f, &v, c, SCREEN_W);
		clock_gettime(CLOCK_MONOTONIC, &b);
		app.scale_ms += (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
		app.drawn++;
		if (app.page == PAGE_VIEW && (t < app.bar_until || app.frozen.data))
			draw_bars(c, f, &v);
		if (app.page == PAGE_VIEW && app.control != VIEW)
			draw_control(c, f, &v);
	} else {
		draw_status(c);
		if (app.control == TYPE)	/* a computer may need a key to wake up */
			draw_control(c, NULL, NULL);
		if (app.control == TYPE)
			text_mid(c, SCREEN_W / 2, SCREEN_H - 13, SMALL,
				 "Keys go to the computer. Fn+Space: back", WHITE);
		else
			draw_chips(c, (const char *const[5]){ "Type", NULL,
				app.cap.state == CAP_NO_DEVICE ? "Demo" : NULL, NULL, "Menu" });
	}
	if (!app.frozen.data)
		cap_frame_done(&app.cap);
	if (app.page == PAGE_MENU)
		draw_menu(c);
	if (t < app.note_until) {
		int w = text_width(SMALL, app.note) + 16;

		fill(c, (SCREEN_W - w) / 2, 128, w, 18, DARK);
		outline(c, (SCREEN_W - w) / 2, 128, w, 18, ACCENT);
		text_mid(c, SCREEN_W / 2, 131, SMALL, app.note, WHITE);
	}
	panel_show(&app.panel, c);
	app.last_draw = t;
	app.dirty = false;
}

/* --- keys ----------------------------------------------------------------- */

static void set_control(enum control to)
{
	if (to == app.control)
		return;
	hid_release(&app.hid);
	app.hold_x = app.hold_y = 0;
	app.control = to;
	app.bar_until = now_ms() + BAR_MS;
	app.dirty = true;
	if (to != VIEW) {
		unfreeze();
		/* Root is asked for here, the first time, not when the app opens. */
		hid_start(&app.hid);
	}
	if (to == MOUSE)	/* so the ring and the computer's pointer agree */
		hid_mouse(&app.hid, app.mx, app.my, 0);
}

static void next_control(void)
{
	bool live = app.cap.state == CAP_STREAMING;

	/* Without a picture there is nothing to point at. */
	set_control(app.control == VIEW ? TYPE : app.control == TYPE && live ? MOUSE : VIEW);
}

/* Move the pointer while its keys are held: slow at first, then faster. */
static void move_pointer(int64_t t)
{
	const struct frame *f = shown_frame();
	double held, speed, step;
	struct view v;

	if (!f || (!app.hold_x && !app.hold_y))
		return;
	v = current_view(f);
	held = (t - app.move_start) / 1000.0;
	speed = held < 0.25 ? 40 : fmin(40 + (held - 0.25) * 400, 360);	/* screen pixels a second */
	step = speed * (t - app.move_last) / 1000.0;
	if (t == app.move_start)
		step = 1;
	app.move_last = t;
	app.mx = clampd(app.mx + app.hold_x * step * v.sw / v.dw / f->w, 0, 1);
	app.my = clampd(app.my + app.hold_y * step * v.sh / v.dh / f->h, 0, 1);
	hid_mouse(&app.hid, app.mx, app.my, 0);
	follow_pointer();
	app.dirty = true;
}

static bool mouse_key(int code, int value)
{
	static const uint8_t left = 1, right = 2, middle = 4;
	uint8_t button = 0;
	int dx = 0, dy = 0;

	switch (code) {
	case KEY_UP: case KEY_F: dy = -1; break;
	case KEY_DOWN: case KEY_X: dy = 1; break;
	case KEY_LEFT: case KEY_Z: dx = -1; break;
	case KEY_RIGHT: case KEY_C: dx = 1; break;
	case KEY_ENTER: case KEY_SPACE: button = left; break;
	case KEY_BACKSPACE: button = right; break;
	case KEY_P: button = middle; break;
	case KEY_R:
	case KEY_V:
		if (value)
			hid_mouse(&app.hid, app.mx, app.my, code == KEY_R ? 1 : -1);
		return true;
	default:
		return false;
	}
	if (value == 2)
		return true;
	if (button) {
		app.hid.buttons = value ? app.hid.buttons | button : app.hid.buttons & ~button;
		hid_mouse(&app.hid, app.mx, app.my, 0);
		app.dirty = true;
		return true;
	}
	if (value) {
		if (!app.hold_x && !app.hold_y)
			app.move_start = app.move_last = now_ms();
		app.hold_x = dx ? dx : app.hold_x;
		app.hold_y = dy ? dy : app.hold_y;
		move_pointer(app.move_last);
	} else {
		if (dx == app.hold_x)
			app.hold_x = dx ? 0 : app.hold_x;
		if (dy == app.hold_y)
			app.hold_y = dy ? 0 : app.hold_y;
	}
	return true;
}

static void close_menu(void)
{
	app.page = PAGE_VIEW;
	if (app.menu_mode != app.preset) {
		app.preset = app.menu_mode;
		unfreeze();
		cap_set_preset(&app.cap, app.preset);
		note("Asking the computer to switch");
	}
	save_settings();
}

static void menu_change(int step)
{
	if (app.row == ROW_MODE)
		app.menu_mode = (app.menu_mode + step + EDID_MODES) % EDID_MODES;
	else if (app.row == ROW_RATE)
		app.rate = (app.rate + step + 4) % 4;
	else if (app.row == ROW_AWAKE)
		app.awake = !app.awake;
}

static void menu_key(int code)
{
	switch (code) {
	case KEY_UP:
	case KEY_F:
		app.row = (app.row + ROWS - 1) % ROWS;
		break;
	case KEY_DOWN:
	case KEY_X:
		app.row = (app.row + 1) % ROWS;
		break;
	case KEY_LEFT:
	case KEY_Z:
	case KEY_5:
		menu_change(-1);
		break;
	case KEY_RIGHT:
	case KEY_C:
	case KEY_7:
		menu_change(1);
		break;
	case KEY_ENTER:
	case KEY_6:
		if (app.row == ROW_CAD) {
			close_menu();
			hid_start(&app.hid);
			if (app.hid.state >= HID_ASLEEP) {
				hid_ctrl_alt_del(&app.hid);
				note("Sent Ctrl+Alt+Del");
			} else {
				uint16_t col;

				note(hid_words(&col));
			}
		} else if (app.row == ROW_SAVE) {
			close_menu();
			save_picture();
		} else if (app.row == ROW_HELP) {
			close_menu();
			app.page = PAGE_HELP;
		} else if (app.row == ROW_QUIT) {
			close_menu();
			app.running = false;
		} else {
			menu_change(1);
		}
		break;
	case KEY_ESC:
	case KEY_4:
	case KEY_8:
		close_menu();
		break;
	}
}

static void on_key(int code, int value)
{
	bool pan_key = code == KEY_UP || code == KEY_DOWN || code == KEY_LEFT || code == KEY_RIGHT ||
		code == KEY_F || code == KEY_X || code == KEY_Z || code == KEY_C;

	if (code == KEY_DVD || code == KEY_FN)
		app.fn = value != 0;
	if (app.fn && code == KEY_SPACE && app.page == PAGE_VIEW) {
		if (value == 1)
			next_control();
		return;
	}
	if (app.control == TYPE && app.page == PAGE_VIEW) {
		/* Repeats are the computer's own business. */
		if (value != 2)
			hid_key(&app.hid, code, value);
		return;
	}
	if (app.control == MOUSE && app.page == PAGE_VIEW && mouse_key(code, value))
		return;
	if (value == 0 || (value == 2 && !pan_key))
		return;
	if (code == KEY_DVD || code == KEY_FN || code == KEY_CD || code == KEY_LEFTSHIFT)
		return;

	app.dirty = true;
	if (app.page == PAGE_MENU) {
		menu_key(code);
		return;
	}
	if (app.page == PAGE_HELP) {
		app.page = PAGE_VIEW;
		return;
	}
	switch (code) {
	case KEY_ESC:
		if (app.control == MOUSE)
			set_control(VIEW);
		else
			app.running = false;
		return;
	case KEY_4:
		set_control(TYPE);
		return;
	case KEY_8:
		hid_release(&app.hid);
		app.hold_x = app.hold_y = 0;
		app.page = PAGE_MENU;
		app.menu_mode = app.preset;
		return;
	case KEY_H:
	case KEY_HELP:
		app.page = PAGE_HELP;
		return;
	}
	if (!shown_frame()) {
		if (code == KEY_6 && app.cap.state == CAP_NO_DEVICE) {
			cap_close(&app.cap);
			cap_init(&app.cap, app.preset, true);
			app.bar_until = now_ms() + BAR_MS;
		}
		return;
	}
	switch (code) {
	case KEY_5:
	case KEY_7:
		app.zoom += code == KEY_7 ? 1 : app.zoom > 0 ? -1 : 0;
		current_view(shown_frame());	/* holds it to the last step */
		if (app.control == MOUSE)
			follow_pointer();
		break;
	case KEY_6:
		set_control(app.control == MOUSE ? VIEW : MOUSE);
		break;
	case KEY_W:
		app.zoom = 0;
		app.cx = app.cy = 0.5;
		break;
	case KEY_SPACE:
		freeze();
		break;
	case KEY_S:
		save_picture();
		break;
	case KEY_ENTER:
		app.bar_until = now_ms() < app.bar_until ? 0 : now_ms() + BAR_MS;
		return;
	case KEY_UP: case KEY_F: pan(0, -1); break;
	case KEY_DOWN: case KEY_X: pan(0, 1); break;
	case KEY_LEFT: case KEY_Z: pan(-1, 0); break;
	case KEY_RIGHT: case KEY_C: pan(1, 0); break;
	default:
		return;
	}
	app.bar_until = now_ms() + BAR_MS;
}

/* --- the loop ------------------------------------------------------------- */

static void update_awake(void)
{
	/* Only a live picture keeps the screen on, never a waiting screen. */
	bool want = app.awake && app.cap.state == CAP_STREAMING && !app.paused;

	if (want != app.awake_sent)
		link_send(app.link, want ? "awake\t1" : "awake\t0");
	app.awake_sent = want;
}

static void on_link(enum link_msg m)
{
	switch (m) {
	case LINK_PAUSE:
		/* Behind another app: free the camera port and its memory. */
		app.paused = true;
		hid_release(&app.hid);
		app.hold_x = app.hold_y = 0;
		app.fn = false;
		cap_stop(&app.cap);
		if (app.kb >= 0)
			close(app.kb);
		app.kb = -1;
		link_send(app.link, "paused");
		app.awake_sent = false;
		break;
	case LINK_RESUME:
		app.paused = false;
		app.kb = keyboard_open();
		app.panel.stale = true;
		app.dirty = true;
		break;
	case LINK_GONE:
		app.link = -1;
		break;
	default:
		break;
	}
}

static void count_fps(int64_t t)
{
	if (t - app.fps_since < 1000)
		return;
	app.fps = (int)((app.cap.frames - app.fps_frames) * 1000.0 / (t - app.fps_since) + 0.5);
	if (app.stats)
		fprintf(stderr, "zerokvm: in %d fps, drawn %d, %.2f ms each\n", app.fps, app.drawn,
			app.drawn ? app.scale_ms / app.drawn : 0);
	app.fps_frames = app.cap.frames;
	app.fps_since = t;
	app.drawn = 0;
	app.scale_ms = 0;
}

int main(int argc, char **argv)
{
	int sigs, demo = 0;
	int64_t bar_was = 0, note_was = 0;
	sigset_t set;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--demo")) {
			demo = 1;
		} else if (!strcmp(argv[i], "--usb-helper")) {
			return usb_helper_main();
		} else if (!strcmp(argv[i], "--stats")) {
			app.stats = true;
		} else if (!strcmp(argv[i], "--edid") && i + 1 < argc) {
			uint8_t e[EDID_SIZE];
			int n = atoi(argv[i + 1]);

			if (n < 0 || n >= EDID_MODES)
				return 2;
			edid_build(n, e);
			return fwrite(e, 1, EDID_SIZE, stdout) == EDID_SIZE ? 0 : 1;
		} else {
			fprintf(stderr, "usage: zerokvm [--demo] [--stats] [--edid 0..3]\n");
			return 2;
		}
	}
	sigemptyset(&set);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGHUP);
	sigaddset(&set, SIGCONT);
	sigprocmask(SIG_BLOCK, &set, NULL);
	sigs = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);

	load_settings();
	if (!panel_open(&app.panel))
		return 1;
	app.kb = keyboard_open();
	if (app.kb < 0)
		fprintf(stderr, "zerokvm: no keyboard\n");
	app.link = link_open();
	cap_init(&app.cap, app.preset, demo);
	hid_init(&app.hid);
	app.cx = app.cy = app.mx = app.my = 0.5;
	app.running = app.dirty = true;
	app.bar_until = now_ms() + BAR_MS;
	app.fps_since = now_ms();

	while (app.running) {
		struct pollfd p[5] = {
			{ .fd = sigs, .events = POLLIN },
			{ .fd = app.kb, .events = POLLIN },
			{ .fd = app.link, .events = POLLIN },
			{ .fd = -1 },
			{ .fd = app.hid.fd, .events = POLLIN },
		};
		int64_t t = now_ms(), next = -1, frame_gap = 1000 / RATES[app.rate];
		bool fresh = false;

		if (!app.paused) {
			enum cap_state was = app.cap.state;

			if (cap_tick(&app.cap))
				fresh = true;
			if (app.cap.state != was) {
				app.dirty = true;
				if (app.cap.state == CAP_STREAMING)
					app.bar_until = t + BAR_MS;
			}
			next = app.cap.next_tick_ms;
			p[3].events = cap_events(&app.cap);
			p[3].fd = p[3].events ? app.cap.fd : -1;
			/* Bars and notes going away need one more draw. */
			if ((bar_was && t >= bar_was) || (note_was && t >= note_was))
				app.dirty = true;
			bar_was = app.bar_until > t ? app.bar_until : 0;
			note_was = app.note_until > t ? app.note_until : 0;
			if (bar_was && bar_was < next)
				next = bar_was;
			if (note_was && note_was < next)
				next = note_was;
			if (app.control != VIEW)
				app.dirty |= hid_tick(&app.hid);
			if (app.hold_x || app.hold_y) {
				if (t - app.move_last >= 15)
					move_pointer(t);
				if (next > app.move_last + 16)
					next = app.move_last + 16;
			}
		}
		if (app.cap.demo && fresh && !app.frozen.data && app.page != PAGE_HELP)
			app.dirty = true;
		update_awake();
		if (app.control == MOUSE && app.cap.state != CAP_STREAMING && !app.paused)
			set_control(VIEW);
		if (app.dirty && !app.paused)
			draw();

		t = now_ms();
		if (poll(p, 5, next < 0 ? -1 : next > t ? (int)(next - t) : 0) < 0) {
			if (errno != EINTR)
				break;
			continue;
		}
		if (p[0].revents) {
			struct signalfd_siginfo si;

			while (read(sigs, &si, sizeof si) == sizeof si) {
				if (si.ssi_signo != SIGCONT)
					app.running = false;
				else
					app.panel.stale = app.dirty = true;
			}
		}
		if (p[2].revents)
			for (enum link_msg m; app.link >= 0 && (m = link_read(app.link)) != LINK_NONE; )
				on_link(m);
		if (p[1].revents && app.kb >= 0) {
			int code, value, r = 0;

			while (app.running && app.kb >= 0 && (r = keyboard_read(app.kb, &code, &value)) > 0)
				on_key(code, value);
			if (r < 0) {
				close(app.kb);
				app.kb = -1;
			}
		}
		if (p[4].revents && p[4].fd == app.hid.fd && hid_ready(&app.hid)) {
			app.dirty = true;
			if (app.control == MOUSE)
				hid_mouse(&app.hid, app.mx, app.my, 0);
		}
		if (p[3].revents && !app.paused && p[3].fd == app.cap.fd &&
		    cap_ready(&app.cap, p[3].revents)) {
			/* A 60 Hz source is drawn every second frame at 30 a second. */
			if (app.cap.state != CAP_STREAMING ||
			    (!app.frozen.data && app.page != PAGE_HELP &&
			     now_ms() - app.last_draw >= frame_gap - 4))
				app.dirty = true;
		}
		count_fps(now_ms());
	}

	hid_stop(&app.hid);
	cap_close(&app.cap);
	unfreeze();
	panel_close(&app.panel);
	return 0;
}
