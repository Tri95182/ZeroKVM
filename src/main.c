/*
 * ZeroKVM: a pocket KVM. The computer's picture comes in through an
 * HDMI-to-CSI adapter or as a USB monitor; the CardputerZero's keyboard goes
 * out over USB or Bluetooth. A phone or laptop can watch and control it too.
 *
 * This file is the device's own screen and keys, and the loop. The picture
 * comes from hub.c, control goes through control.c, the page through web.c.
 */
#include "control.h"
#include "draw.h"
#include "edid.h"
#include "hub.h"
#include "platform.h"
#include "png.h"
#include "scale.h"
#include "web.h"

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

#define FAR INT64_MAX

enum page { PAGE_VIEW, PAGE_MENU, PAGE_HELP, PAGE_PHONE, PAGE_BT };
enum row { ROW_SOURCE, ROW_PHONE, ROW_BT, ROW_MODE, ROW_MOUSE, ROW_CAD, ROW_RATE, ROW_AWAKE, ROW_SAVE, ROW_HELP,
	ROW_QUIT, ROWS };
#define ROWS_SEEN 7
/* Where the device's own keys go. */
enum keys { VIEW, TYPE, MOUSE };

static struct {
	struct hub hub;
	struct web web;
	struct bt bt;
	char code[8];			/* typed so far, for a computer that pairs */
	struct control control;
	struct panel panel;
	struct hid hid;
	enum keys keys;
	bool fn;
	int hold_x, hold_y;		/* pointer keys held: -1, 0, 1 */
	int64_t move_start, move_last;
	int kb, link;
	bool running, paused, dirty, awake_sent;
	enum page page;
	int row, top;			/* the menu's: picked, and first one seen */
	int menu_mode;			/* picked in the menu, used once it closes */
	enum pick menu_pick;
	bool pending;			/* a new picture waits to be drawn */
	/* the view: zoom step and its centre, 0 to 1 across the picture */
	int zoom;
	double cx, cy;
	struct frame frozen;		/* a copy, when data is set */
	int64_t bar_until, note_until, last_draw;
	char note[48];
	/* settings */
	int preset, rate;
	bool awake, phone, by_bt;	/* by_bt: keys go over Bluetooth */
	int64_t asked;			/* when a pairing question last came or went */
	/* figures */
	bool stats;
	int drawn, fps;
	unsigned long fps_frames;	/* the source's count at fps_since */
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
		else if (!strcmp(key, "source"))
			app.hub.pick = v == FROM_USB || v == FROM_ADAPTER ? v : FROM_HDMI;
		else if (!strcmp(key, "mouse"))
			app.control.normal = v;
		else if (!strcmp(key, "phone"))
			app.phone = v;
		else if (!strcmp(key, "bluetooth"))
			app.by_bt = v;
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
	fprintf(f, "version=1\nmode=%d\nrate=%d\nawake=%d\nsource=%d\nmouse=%d\nphone=%d\nbluetooth=%d\n", app.preset,
		app.rate, app.awake, app.hub.pick == FROM_DEMO ? FROM_HDMI : app.hub.pick, app.control.normal,
		app.phone, app.by_bt);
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
	return app.frozen.data ? &app.frozen : app.hub.now->frame(app.hub.now);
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
	x = app.control.x * f->w;
	y = app.control.y * f->h;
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
	f = app.hub.now->frame(app.hub.now);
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
	struct words w;

	app.hub.now->words(app.hub.now, &w);
	fill(c, 0, 0, SCREEN_W, SCREEN_H, DARK);
	text_mid(c, SCREEN_W / 2, 32, BIG, w.title, w.trouble ? WARN : WHITE);
	for (int i = 0; i < 3; i++)
		text_mid(c, SCREEN_W / 2, 64 + i * 16, SMALL, w.line[i],
			 !strncmp(w.line[i], "sudo", 4) ? ACCENT : WHITE);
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
	static char s[80];
	const struct bt *b = &app.bt;

	*col = WARN;
	if (app.by_bt) {
		switch (b->state) {
		case BT_READY:
			*col = GOOD;
			snprintf(s, sizeof s, "Bluetooth: %.28s", b->name);
			return s;
		case BT_CONNECTED: snprintf(s, sizeof s, "Connecting to %.28s", b->name); return s;
		case BT_WAITING: snprintf(s, sizeof s, "Waiting for %.28s", b->name); return s;
		case BT_STARTING: return "Starting Bluetooth";
		case BT_IDLE: return "Pair a computer first: press B";
		case BT_PAIRING: return "Pairing";
		case BT_NO_RADIO: return "Turn Bluetooth on in Settings";
		case BT_FAILED: return b->p.error;
		default: return "Bluetooth off";
		}
	}
	if (app.hub.pick == FROM_ADAPTER)
		return "Keys need Bluetooth here: press B";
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
	if (hid_state(&app.hid) != HID_READY) {
		int w = text_width(SMALL, s) + 12;

		fill(c, (SCREEN_W - w) / 2, 18, w, 16, DARK);
		text_mid(c, SCREEN_W / 2, 20, SMALL, s, col);
	}
	/* With a normal mouse only the computer knows where its pointer is. */
	if (app.keys == MOUSE && f && !app.control.normal) {
		/* A ring around the pointer: at this size the computer's own is a few pixels. */
		int x = v->dx + (int)((app.control.x * f->w - v->sx) * v->dw / v->sw);
		int y = v->dy + (int)((app.control.y * f->h - v->sy) * v->dh / v->sh);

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
	if (app.hub.now->hz > 0)
		snprintf(s, sizeof s, "%dx%d %.0fHz", f->w, f->h, app.hub.now->hz);
	else
		snprintf(s, sizeof s, "%dx%d USB", f->w, f->h);
	text(c, 4, 1, SMALL, s, WHITE);
	text_mid(c, 175, 1, SMALL, app.frozen.data ? "frozen" : zoom_words(f), app.frozen.data ? WARN : ACCENT);
	snprintf(s, sizeof s, "%d fps", app.fps);
	text(c, SCREEN_W - 4 - text_width(SMALL, s), 1, SMALL, s, GREY);
	if (app.keys == TYPE) {
		shade(c, 0, SCREEN_H - 15, SCREEN_W, 15);
		text_mid(c, SCREEN_W / 2, SCREEN_H - 13, SMALL,
			 "Keys go to the computer. Fn+Space: mouse, view", WHITE);
	} else {
		draw_chips(c, app.keys == MOUSE ? mouse : view);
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

static const char *const picks[] = { "C790", "USB cable", "demo", "USB adapter" };

static void draw_menu(uint16_t *c)
{
	static const char *const names[ROWS] = {
		"Picture from", "Phone viewing", "Bluetooth keys", "Ask computer for", "Mouse", "Send Ctrl+Alt+Del",
		"Frames a second", "Keep screen on", "Save picture", "Keys", "Quit",
	};

	if (app.row < app.top)
		app.top = app.row;
	if (app.row >= app.top + ROWS_SEEN)
		app.top = app.row - ROWS_SEEN + 1;
	shade(c, 0, 0, SCREEN_W, SCREEN_H);
	fill(c, 24, 4, 272, 148, DARK);
	outline(c, 24, 4, 272, 148, GREY);
	for (int i = app.top; i < app.top + ROWS_SEEN; i++) {
		int y = 7 + (i - app.top) * 20;
		char v[32] = "";

		if (i == ROW_SOURCE)
			snprintf(v, sizeof v, "< %s >", picks[app.menu_pick]);
		else if (i == ROW_PHONE)
			strcpy(v, app.phone ? "on" : "off");
		else if (i == ROW_BT)
			strcpy(v, app.by_bt ? "on" : "off");
		else if (i == ROW_MODE)
			snprintf(v, sizeof v, app.menu_pick == FROM_ADAPTER ? "< %s >" : "< %s %dHz >",
				 edid_modes[app.menu_mode].label, edid_modes[app.menu_mode].hz);
		else if (i == ROW_MOUSE)
			strcpy(v, app.control.normal ? "< normal >" : "< exact >");
		else if (i == ROW_RATE)
			snprintf(v, sizeof v, "< %d >", RATES[app.rate]);
		else if (i == ROW_AWAKE)
			strcpy(v, app.awake ? "< yes >" : "< no >");
		if (i == app.row)
			fill(c, 26, y, 264, 19, SELECT);
		text(c, 32, y + 1, BIG, i == ROW_MODE && app.menu_pick == FROM_ADAPTER ? "Picture size" : names[i], WHITE);
		text(c, 286 - text_width(SMALL, v), y + 3, SMALL, v, ACCENT);
	}
	/* How far down the list this is. */
	fill(c, 292, 7 + app.top * 140 / ROWS, 2, 140 * ROWS_SEEN / ROWS, GREY);
	draw_chips(c, (const char *const[5]){ "Back", "<", "Select", ">", "Close" });
}

static void draw_phone(uint16_t *c)
{
	const struct web *w = &app.web;
	uint16_t col;
	char s[96];

	fill(c, 0, 0, SCREEN_W, SCREEN_H, DARK);
	text(c, 8, 5, BIG, "Phone viewing", WHITE);
	snprintf(s, sizeof s, w->viewers ? "%d watching" : "nobody watching", w->viewers);
	if (w->state == WEB_UP)
		text(c, SCREEN_W - 8 - text_width(SMALL, s), 7, SMALL, s, w->viewers ? GOOD : GREY);
	switch (w->state) {
	case WEB_OFF:
		text(c, 8, 34, SMALL, "See and control the computer from a phone", WHITE);
		text(c, 8, 50, SMALL, "or laptop on the same Wi-Fi.", WHITE);
		text(c, 8, 74, SMALL, "Press 6 to turn it on.", ACCENT);
		break;
	case WEB_STARTING:
		text(c, 8, 34, SMALL, "Starting...", WHITE);
		break;
	case WEB_FAILED:
		text(c, 8, 34, SMALL, "It can't run:", WARN);
		text(c, 8, 50, SMALL, w->p.error, WHITE);
		text(c, 8, 74, SMALL, "Press 6 to turn it off.", ACCENT);
		break;
	case WEB_UP:
		if (!w->address[0]) {
			text(c, 8, 34, SMALL, "Connect this device to Wi-Fi first.", WARN);
			break;
		}
		text(c, 8, 28, SMALL, "Open in a browser on the same Wi-Fi:", GREY);
		text(c, 8, 42, BIG, w->address, ACCENT);
		text(c, 8, 64, SMALL, "Password:", GREY);
		if (w->password[0])
			text(c, 68, 62, BIG, w->password, WHITE);
		else
			text(c, 68, 64, SMALL, "the one from before. 5 makes a new one", WHITE);
		text(c, 8, 86, SMALL, "The browser warns the first time. This is", GREY);
		text(c, 8, 99, SMALL, "right if its SHA-256 fingerprint starts with", GREY);
		text(c, 8, 112, SMALL, w->fingerprint, WHITE);
		snprintf(s, sizeof s, "Keys: %s", hid_words(&col));
		text(c, 8, 132, SMALL, s, col);
		break;
	}
	draw_chips(c, (const char *const[5]){ "Back", w->state == WEB_UP ? "New pass" : NULL,
		app.phone ? "Turn off" : "Turn on", NULL, "Close" });
}

static void draw_bt(uint16_t *c)
{
	const struct bt *b = &app.bt;
	char s[96];

	fill(c, 0, 0, SCREEN_W, SCREEN_H, DARK);
	text(c, 8, 5, BIG, "Bluetooth keys", WHITE);
	if (b->ask != ASK_NONE) {
		snprintf(s, sizeof s, "%.40s wants to pair.", b->who[0] ? b->who : "A computer");
		text(c, 8, 32, SMALL, s, WHITE);
		if (b->ask == ASK_CONFIRM)
			text(c, 8, 48, SMALL, "Does it show this code?", WHITE);
		else if (b->ask == ASK_SHOW)
			text(c, 8, 48, SMALL, "Type this code on it, then Enter there:", WHITE);
		else if (b->ask == ASK_ENTER)
			text(c, 8, 48, SMALL, "Type the code it shows, then Enter:", WHITE);
		else
			text(c, 8, 48, SMALL, "It gives no code. Is this your computer?", WARN);
		if (b->ask != ASK_ALLOW) {
			const char *code = b->ask == ASK_ENTER ? app.code : b->code;

			outline(c, 116, 74, 88, 28, ACCENT);
			text_mid(c, SCREEN_W / 2, 80, BIG, code, WHITE);
		}
		if (b->ask == ASK_CONFIRM || b->ask == ASK_ALLOW)
			draw_chips(c, (const char *const[5]){ "No", NULL, "Yes", NULL, NULL });
		else
			text_mid(c, SCREEN_W / 2, SCREEN_H - 13, SMALL, "Esc: don't pair", WHITE);
		return;
	}
	switch (b->state) {
	case BT_OFF:
		text(c, 8, 34, SMALL, "Type and point over Bluetooth, not USB.", WHITE);
		text(c, 8, 50, SMALL, "The side switch may then stay on Host.", WHITE);
		text(c, 8, 66, SMALL, "It doesn't reach most BIOS screens.", GREY);
		text(c, 8, 90, SMALL, "Press 6 to turn it on.", ACCENT);
		break;
	case BT_STARTING:
		text(c, 8, 34, SMALL, "Starting...", WHITE);
		break;
	case BT_FAILED:
		text(c, 8, 34, SMALL, "It can't run:", WARN);
		text(c, 8, 50, SMALL, b->p.error, WHITE);
		break;
	case BT_NO_RADIO:
		text(c, 8, 34, SMALL, "Bluetooth is off on this device.", WARN);
		text(c, 8, 50, SMALL, "Turn it on in the system's settings.", WHITE);
		break;
	case BT_IDLE:
		text(c, 8, 34, SMALL, "No computer is paired yet.", WHITE);
		text(c, 8, 50, SMALL, "Press 5 to pair one.", ACCENT);
		break;
	case BT_PAIRING:
		text(c, 8, 34, SMALL, "On the computer, add a Bluetooth device", WHITE);
		text(c, 8, 50, SMALL, "and pick this one:", WHITE);
		text(c, 8, 70, BIG, b->name, ACCENT);
		text(c, 8, 98, SMALL, "It can be found for 3 minutes.", GREY);
		break;
	case BT_WAITING:
	case BT_CONNECTED:
	case BT_READY:
		text(c, 8, 34, SMALL, b->state == BT_WAITING ? "Waiting for this computer:" :
		     b->state == BT_READY ? "Connected to" : "Connecting to", WHITE);
		text(c, 8, 50, BIG, b->name, b->state == BT_READY ? GOOD : ACCENT);
		if (b->state == BT_WAITING)
			text(c, 8, 74, SMALL, "If it doesn't come, pick it there again.", GREY);
		text(c, 8, 98, SMALL, "7 forgets all computers.", GREY);
		break;
	}
	draw_chips(c, (const char *const[5]){ "Back", b->state >= BT_IDLE ?
		b->state == BT_PAIRING ? "Stop" : "Pair" : NULL, app.by_bt ? "Turn off" : "Turn on",
		b->state >= BT_WAITING && b->state != BT_PAIRING ? "Forget" : NULL, "Close" });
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
		{ "8 H N B Esc", "menu, keys, phone, Bluetooth, back" },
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
	bool covered = app.page >= PAGE_HELP;
	const struct frame *f = covered ? NULL : shown_frame();

	if (app.page == PAGE_HELP) {
		draw_help(c);
	} else if (app.page == PAGE_PHONE) {
		draw_phone(c);
	} else if (app.page == PAGE_BT) {
		draw_bt(c);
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
		if (app.page == PAGE_VIEW && app.keys != VIEW)
			draw_control(c, f, &v);
	} else {
		draw_status(c);
		if (app.keys == TYPE)	/* a computer may need a key to wake up */
			draw_control(c, NULL, NULL);
		if (app.keys == TYPE)
			text_mid(c, SCREEN_W / 2, SCREEN_H - 13, SMALL,
				 "Keys go to the computer. Fn+Space: back", WHITE);
		else
			draw_chips(c, (const char *const[5]){ "Type",
				app.hub.now->absent ? "USB cable" : NULL,
				app.hub.now->absent ? "Demo" : NULL,
				!app.hub.now->absent ? NULL : app.hub.pick == FROM_ADAPTER ? "C790" : "Adapter",
				"Menu" });
	}
	if (f && !app.frozen.data)
		app.hub.now->done(app.hub.now);
	if (app.web.viewers && !covered && app.page != PAGE_MENU) {
		/* Never without the person at the device knowing. */
		const char *s = app.control.owner == WEB ? "phone in control" : "phone watching";
		int w = text_width(SMALL, s) + 8;

		fill(c, 4, 19, w, 15, DARK);
		text(c, 8, 20, SMALL, s, app.control.owner == WEB ? WARN : GOOD);
	}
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
	app.dirty = app.pending = false;
}

/* --- keys ----------------------------------------------------------------- */

/* What the keys need, by the way they go. Root is asked for here, not when the app opens. */
static void start_keys(void)
{
	if (app.by_bt)
		bt_start(&app.bt);
	/* A USB adapter has the only USB controller, as its host. */
	if ((!app.by_bt && app.hub.pick != FROM_ADAPTER) || app.hub.pick == FROM_USB)
		hid_start(&app.hid, app.hub.pick == FROM_USB);
}

static void set_keys(enum keys to)
{
	if (to == app.keys)
		return;
	hid_release(&app.hid);
	app.hold_x = app.hold_y = 0;
	app.keys = to;
	app.bar_until = now_ms() + BAR_MS;
	app.dirty = true;
	if (to == VIEW) {
		control_leave(&app.control, DEVICE);
		return;
	}
	control_take(&app.control, DEVICE);
	unfreeze();
	start_keys();
	if (to == MOUSE && !app.control.normal)	/* so the ring and the computer's pointer agree */
		hid_mouse(&app.hid, app.control.x, app.control.y, 0);
}

static void next_keys(void)
{
	/* Without a picture there is nothing to point at. */
	set_keys(app.keys == VIEW ? TYPE : app.keys == TYPE && app.hub.now->live ? MOUSE : VIEW);
}

/* Take the picture from somewhere else, or in another mode. */
static void use_source(enum pick pick, int mode)
{
	bool usb = pick == FROM_USB, was_usb = app.hub.pick == FROM_USB;
	bool adapter = pick == FROM_ADAPTER, was_adapter = app.hub.pick == FROM_ADAPTER;

	unfreeze();
	app.preset = mode;
	/* The computer reads what a USB monitor can do when it is plugged in: do that again. */
	if (usb || was_usb || adapter) {
		usbmon_detach(&app.hub.usb);
		hid_stop(&app.hid);
	}
	if (pick != app.hub.pick)
		hub_pick(&app.hub, pick, mode);
	else
		app.hub.now->set_mode(app.hub.now, mode);
	if (usb || ((was_usb || was_adapter) && (app.keys != VIEW || app.phone)))
		start_keys();
	app.bar_until = now_ms() + BAR_MS;
	app.dirty = true;
}

static void set_bt(bool on)
{
	hid_release(&app.hid);
	app.by_bt = on;
	app.hid.bt = on ? &app.bt : NULL;
	if (on && app.hub.pick != FROM_USB)
		hid_stop(&app.hid);
	if (!on)
		bt_stop(&app.bt);
	if (on || app.keys != VIEW || app.phone)
		start_keys();
	save_settings();
}

static void set_phone(bool on)
{
	app.phone = on;
	if (on) {
		web_start(&app.web);
		start_keys();
	} else {
		web_stop(&app.web);
		control_leave(&app.control, WEB);
	}
	save_settings();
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
	control_point(&app.control, app.control.x + app.hold_x * step * v.sw / v.dw / f->w,
		      app.control.y + app.hold_y * step * v.sh / v.dh / f->h, 0, f->w, f->h);
	follow_pointer();
	app.dirty = true;
}

/* A button or the wheel, where the pointer is. */
static void point_here(int wheel)
{
	control_point(&app.control, app.control.x, app.control.y, wheel, 0, 0);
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
			point_here(code == KEY_R ? 1 : -1);
		return true;
	default:
		return false;
	}
	if (value == 2)
		return true;
	if (button) {
		app.hid.buttons = value ? app.hid.buttons | button : app.hid.buttons & ~button;
		point_here(0);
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
	if (app.menu_pick != app.hub.pick || app.menu_mode != app.preset) {
		if (app.menu_pick == app.hub.pick)
			note(app.menu_pick == FROM_ADAPTER ? "Changing the size" : "Asking the computer to switch");
		use_source(app.menu_pick, app.menu_mode);
	}
	save_settings();
}

static enum pick next_pick(enum pick from, int step)
{
	static const enum pick order[3] = { FROM_HDMI, FROM_USB, FROM_ADAPTER };

	for (int i = 0; i < 3; i++)
		if (order[i] == from)
			return order[(i + step + 3) % 3];
	return FROM_HDMI;
}

static void menu_change(int step)
{
	if (app.row == ROW_SOURCE)
		app.menu_pick = next_pick(app.menu_pick, step);
	else if (app.row == ROW_MOUSE)
		app.control.normal = !app.control.normal;
	else if (app.row == ROW_MODE)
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
			start_keys();
			if (hid_state(&app.hid) >= HID_ASLEEP) {
				hid_ctrl_alt_del(&app.hid);
				note("Sent Ctrl+Alt+Del");
			} else {
				uint16_t col;

				note(hid_words(&col));
			}
		} else if (app.row == ROW_PHONE) {
			close_menu();
			app.page = PAGE_PHONE;
		} else if (app.row == ROW_BT) {
			close_menu();
			app.page = PAGE_BT;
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

static void phone_key(int code)
{
	switch (code) {
	case KEY_5:
		if (app.web.state == WEB_UP)
			web_new_password(&app.web);
		break;
	case KEY_6:
	case KEY_ENTER:
		set_phone(!app.phone);
		break;
	case KEY_ESC:
	case KEY_4:
	case KEY_8:
	case KEY_N:
		app.page = PAGE_VIEW;
		break;
	}
}

static void bt_key(int code)
{
	static const int digits[10] = { KEY_0, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9 };
	struct bt *b = &app.bt;
	size_t n = strlen(app.code);

	/* 6 is Yes with a question there and Turn off without: nobody can mean one that came just now. */
	if ((code == KEY_6 || code == KEY_ENTER) && b->ask != ASK_ENTER && now_ms() - app.asked < 700)
		return;
	if (b->ask == ASK_ENTER) {
		for (int i = 0; i < 10; i++)
			if (code == digits[i] && n < 6) {
				app.code[n] = '0' + i;
				app.code[n + 1] = 0;
			}
		if (code == KEY_BACKSPACE && n)
			app.code[n - 1] = 0;
		if (code == KEY_ENTER && n) {
			bt_code(b, app.code);
			app.code[0] = 0;
		}
	}
	if (b->ask != ASK_NONE) {
		bool asked = b->ask == ASK_CONFIRM || b->ask == ASK_ALLOW;

		if (asked && (code == KEY_6 || code == KEY_ENTER))
			bt_answer(b, true);
		else if (asked && (code == KEY_4 || code == KEY_ESC))
			bt_answer(b, false);
		else if (code == KEY_ESC)
			bt_pair(b, false);
		return;
	}
	switch (code) {
	case KEY_5:
		if (b->state >= BT_IDLE)
			bt_pair(b, b->state != BT_PAIRING);
		break;
	case KEY_6:
	case KEY_ENTER:
		set_bt(!app.by_bt);
		break;
	case KEY_7:
		if (b->state >= BT_WAITING && b->state != BT_PAIRING)
			bt_forget(b);
		break;
	case KEY_ESC:
	case KEY_4:
	case KEY_8:
	case KEY_B:
		/* Nobody new gets in once this page is gone. */
		if (b->state == BT_PAIRING)
			bt_pair(b, false);
		app.page = PAGE_VIEW;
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
			next_keys();
		return;
	}
	if (app.keys == TYPE && app.page == PAGE_VIEW) {
		/* Repeats are the computer's own business. */
		if (value != 2)
			hid_key(&app.hid, code, value);
		return;
	}
	if (app.keys == MOUSE && app.page == PAGE_VIEW && mouse_key(code, value))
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
	if (app.page == PAGE_PHONE) {
		phone_key(code);
		return;
	}
	if (app.page == PAGE_BT) {
		bt_key(code);
		return;
	}
	if (app.page == PAGE_HELP) {
		app.page = PAGE_VIEW;
		return;
	}
	switch (code) {
	case KEY_ESC:
		if (app.keys == MOUSE)
			set_keys(VIEW);
		else
			app.running = false;
		return;
	case KEY_4:
		set_keys(TYPE);
		return;
	case KEY_8:
		if (app.control.owner == DEVICE)
			hid_release(&app.hid);
		app.hold_x = app.hold_y = 0;
		app.page = PAGE_MENU;
		app.menu_mode = app.preset;
		app.menu_pick = app.hub.pick;
		return;
	case KEY_H:
	case KEY_HELP:
		app.page = PAGE_HELP;
		return;
	case KEY_N:
		app.page = PAGE_PHONE;
		return;
	case KEY_B:
		app.page = PAGE_BT;
		return;
	}
	if (!shown_frame()) {
		if (code == KEY_6 && app.hub.now->absent)
			use_source(FROM_DEMO, app.preset);
		else if (code == KEY_6 && app.hub.pick == FROM_USB && app.hid.state == HID_FAILED)
			start_keys();
		if ((code == KEY_5 || code == KEY_7) && app.hub.now->absent) {
			use_source(code == KEY_5 ? FROM_USB : app.hub.pick == FROM_ADAPTER ? FROM_HDMI : FROM_ADAPTER,
				   app.preset);
			save_settings();
		}
		return;
	}
	switch (code) {
	case KEY_5:
	case KEY_7:
		app.zoom += code == KEY_7 ? 1 : app.zoom > 0 ? -1 : 0;
		current_view(shown_frame());	/* holds it to the last step */
		if (app.keys == MOUSE)
			follow_pointer();
		break;
	case KEY_6:
		set_keys(app.keys == MOUSE ? VIEW : MOUSE);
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
	bool want = app.awake && app.hub.now->live && !app.paused;

	if (want != app.awake_sent)
		link_send(app.link, want ? "awake\t1" : "awake\t0");
	app.awake_sent = want;
}

static void on_link(enum link_msg m)
{
	switch (m) {
	case LINK_PAUSE:
		/* Behind another app: free the camera port and its memory, unless a phone looks. */
		app.paused = true;
		if (app.control.owner == DEVICE)
			hid_release(&app.hid);
		app.hold_x = app.hold_y = 0;
		app.fn = false;
		hub_watch(&app.hub, false, app.web.viewers);
		if (app.kb >= 0)
			close(app.kb);
		app.kb = -1;
		link_send(app.link, "paused");
		app.awake_sent = false;
		break;
	case LINK_RESUME:
		app.paused = false;
		hub_watch(&app.hub, true, app.web.viewers);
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
	if (app.hub.now->frames < app.fps_frames)	/* another source, which starts at 0 */
		app.fps_frames = 0;
	app.fps = (int)((app.hub.now->frames - app.fps_frames) * 1000.0 / (t - app.fps_since) + 0.5);
	if (app.stats)
		fprintf(stderr, "zerokvm: in %d fps, drawn %d, %.2f ms each\n", app.fps, app.drawn,
			app.drawn ? app.scale_ms / app.drawn : 0);
	app.fps_frames = app.hub.now->frames;
	app.fps_since = t;
	app.drawn = 0;
	app.scale_ms = 0;
}

/* The source had something to say; news if it changed anything. */
static void on_source(bool news)
{
	static const struct source *last;
	static bool was_live;
	static uint32_t serial;
	struct source *s = app.hub.now;
	const struct frame *f;

	if (s != last || s->live != was_live) {
		app.dirty = true;
		if (s->live)
			app.bar_until = now_ms() + BAR_MS;
	}
	if (s != last)
		serial = 0;
	last = s;
	was_live = s->live;
	if (!s->live) {
		app.dirty |= news;	/* other words, maybe */
		return;
	}
	if (s->whole) {
		if (s->frames == serial)
			return;
		serial = s->frames;
		web_renewed(&app.web);
	} else {
		f = s->frame(s);
		if (!f || f->serial == serial)
			return;
		serial = f->serial;
		web_changed(&app.web, f);
	}
	if (!app.frozen.data && app.page < PAGE_HELP)
		app.pending = true;
}

/* What someone on the page did. */
static void on_web(const struct web_msg *m)
{
	const struct frame *f;

	switch (m->what) {
	case WEB_NEWS:
		hub_watch(&app.hub, !app.paused, app.web.viewers);
		if (!app.web.viewers)
			control_leave(&app.control, WEB);
		app.dirty = true;
		return;
	case WEB_TAKE:
		if (app.keys != VIEW) {
			set_keys(VIEW);
			note("The phone took control");
		}
		control_take(&app.control, WEB);
		start_keys();
		app.dirty = true;
		return;
	case WEB_LEAVE:
		app.dirty |= control_leave(&app.control, WEB);
		return;
	default:
		break;
	}
	if (app.control.owner != WEB)
		return;
	switch (m->what) {
	case WEB_KEY:
		hid_usage(&app.hid, m->n[0], m->n[1]);
		break;
	case WEB_POINT:
		f = app.hub.now->frame(app.hub.now);
		app.hid.buttons = m->n[2];
		control_point(&app.control, m->n[0] / 32767.0, m->n[1] / 32767.0, m->n[3],
			      f ? f->w : 0, f ? f->h : 0);
		break;
	case WEB_MOVE:
		app.hid.buttons = m->n[2];
		hid_move(&app.hid, m->n[0], m->n[1], m->n[3]);
		break;
	default:
		hid_release(&app.hid);
	}
}

/* Tell the page what changed. Returns when to look again. */
static int64_t update_web(int64_t t)
{
	struct source *s = app.hub.now;
	const struct frame *f;
	int64_t due;
	uint16_t col;

	if (app.web.p.fd < 0)
		return FAR;
	web_owner(&app.web, app.control.owner);
	web_keys(&app.web, hid_state(&app.hid), hid_words(&col));
	if (!app.web.viewers)
		return FAR;
	if (!s->live) {
		struct words w;

		s->words(s, &w);
		web_status(&app.web, &w);
		return FAR;
	}
	due = web_due(&app.web, t);
	if (due)
		return due;
	f = s->frame(s);
	if (!f)		/* a new mode, and its first picture is still to come */
		return FAR;
	web_send(&app.web, f, t);
	s->done(s);
	return web_due(&app.web, t);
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
			return usb_helper_main(i + 1 < argc && !strcmp(argv[i + 1], "monitor"));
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
	sigaddset(&set, SIGCHLD);
	sigprocmask(SIG_BLOCK, &set, NULL);
	sigs = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);

	load_settings();
	if (!panel_open(&app.panel))
		return 1;
	app.kb = keyboard_open();
	if (app.kb < 0)
		fprintf(stderr, "zerokvm: no keyboard\n");
	app.link = link_open();
	hid_init(&app.hid);
	web_init(&app.web);
	bt_init(&app.bt);
	app.hid.bt = app.by_bt ? &app.bt : NULL;
	hub_init(&app.hub, demo ? FROM_DEMO : app.hub.pick, app.preset, &app.hid);
	app.control.hid = &app.hid;
	app.cx = app.cy = app.control.x = app.control.y = 0.5;
	app.running = app.dirty = true;
	app.bar_until = now_ms() + BAR_MS;
	app.fps_since = now_ms();
	if (app.hub.pick == FROM_USB || app.phone || app.by_bt)
		start_keys();
	if (app.phone)
		web_start(&app.web);

	while (app.running) {
		struct source *src = app.hub.now;
		struct pollfd p[7] = {
			{ .fd = sigs, .events = POLLIN },
			{ .fd = app.kb, .events = POLLIN },
			{ .fd = app.link, .events = POLLIN },
			{ .fd = -1 },
			{ .fd = app.hid.fd, .events = POLLIN },
			{ .fd = app.web.p.fd, .events = POLLIN },
			{ .fd = app.bt.p.fd, .events = POLLIN },
		};
		int64_t t = now_ms(), next = FAR, due, frame_gap = 1000 / RATES[app.rate] - 4;

		if (hub_busy(&app.hub)) {
			if (t >= src->next_ms)
				on_source(src->tick(src));
			if (src->next_ms < next)
				next = src->next_ms;
			p[3].fd = src->wait(src, &p[3].events);
			if (app.keys != VIEW || app.phone || app.hub.pick == FROM_USB)
				app.dirty |= hid_tick(&app.hid);
		}
		if (app.keys == MOUSE && !src->live && !app.paused)
			set_keys(VIEW);
		due = update_web(t);
		if (due < next)
			next = due;
		if (!app.paused) {
			/* Bars and notes going away need one more draw. */
			if ((bar_was && t >= bar_was) || (note_was && t >= note_was))
				app.dirty = true;
			bar_was = app.bar_until > t ? app.bar_until : 0;
			note_was = app.note_until > t ? app.note_until : 0;
			if (bar_was && bar_was < next)
				next = bar_was;
			if (note_was && note_was < next)
				next = note_was;
			if (app.hold_x || app.hold_y) {
				if (t - app.move_last >= 15)
					move_pointer(t);
				if (next > app.move_last + 16)
					next = app.move_last + 16;
			}
			if (app.pending && t - app.last_draw >= frame_gap)
				app.dirty = true;
			else if (app.pending && next > app.last_draw + frame_gap)
				next = app.last_draw + frame_gap;
		}
		update_awake();
		if (app.dirty && !app.paused)
			draw();

		t = now_ms();
		if (poll(p, 7, next == FAR ? -1 : next <= t ? 0 : next - t > 60000 ? 60000 : (int)(next - t)) < 0) {
			if (errno != EINTR)
				break;
			continue;
		}
		if (p[0].revents) {
			struct signalfd_siginfo si;

			while (read(sigs, &si, sizeof si) == sizeof si) {
				if (si.ssi_signo == SIGCHLD) {
					hid_reap(&app.hid);
					program_reap(&app.web.p);
					program_reap(&app.bt.p);
				} else if (si.ssi_signo == SIGCONT) {
					app.panel.stale = app.dirty = true;
				} else {
					app.running = false;
				}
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
			if (app.hid.ep0 >= 0) {
				usbmon_attach(&app.hub.usb, app.hid.ep0, app.hid.bulk);
				app.hid.ep0 = app.hid.bulk = -1;
			}
			if (app.hid.fd < 0)
				usbmon_detach(&app.hub.usb);
			if (app.keys == MOUSE && !app.control.normal)
				hid_mouse(&app.hid, app.control.x, app.control.y, 0);
		}
		if (p[5].revents)
			for (struct web_msg m; web_read(&app.web, &m); )
				on_web(&m);
		enum bt_ask asked = app.bt.ask;

		if (p[6].revents && bt_read(&app.bt)) {
			if (app.bt.ask != asked)
				app.asked = now_ms();
			app.dirty = true;
			if (app.bt.ask != ASK_ENTER)
				app.code[0] = 0;
			if (app.bt.ask != ASK_NONE && app.keys == VIEW && app.page != PAGE_MENU)
				app.page = PAGE_BT;
		}
		/* A key may just have changed the source. */
		if (p[3].revents && hub_busy(&app.hub) && src == app.hub.now)
			on_source(src->ready(src, p[3].revents));
		count_fps(now_ms());
	}

	web_stop(&app.web);
	hid_release(&app.hid);
	bt_stop(&app.bt);
	app.hub.now->close(app.hub.now);
	hid_stop(&app.hid);
	unfreeze();
	panel_close(&app.panel);
	return 0;
}
