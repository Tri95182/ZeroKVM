/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "usbmon.h"
#include "capture.h"
#include "edid.h"

#include <errno.h>
#include <linux/usb/functionfs.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#define BULK_READ 65536		/* a whole transfer of Linux's driver; a multiple of 512 */
#define FAR INT64_MAX

static void tell_app(struct usbmon *u)
{
	uint64_t one = 1;

	(void)!write(u->event, &one, sizeof one);
}

/* --- the two threads: neither endpoint can be polled for data ------------- */

static void answer(struct usbmon *u, const struct usb_ctrlrequest *r)
{
	static uint8_t data[65536];
	uint8_t reply[DL_REPLY_MAX];
	int len = le16toh(r->wLength), n;
	bool in = r->bRequestType & USB_DIR_IN;

	if (!in && len && read(u->ep0, data, len) != len)
		return;		/* the computer gave up on it */
	pthread_mutex_lock(&u->lock);
	n = dl_control(u->dl, r->bRequestType, r->bRequest, le16toh(r->wValue), le16toh(r->wIndex),
		       len, data, reply);
	pthread_mutex_unlock(&u->lock);
	/* Moving data the wrong way is how FunctionFS is told to refuse. */
	if (in && n >= 0)
		(void)!write(u->ep0, reply, n < len ? n : len);
	else if (in)
		(void)!read(u->ep0, data, 0);
	else if (!len && n >= 0)
		(void)!read(u->ep0, data, 0);
	else if (!len)
		(void)!write(u->ep0, data, 0);
}

static void set_enabled(struct usbmon *u, bool on)
{
	pthread_mutex_lock(&u->lock);
	if (!on)
		dl_reset(u->dl);
	u->enabled = on;
	pthread_cond_broadcast(&u->enabled_cond);
	pthread_mutex_unlock(&u->lock);
	tell_app(u);
}

static void *control_thread(void *arg)
{
	struct usbmon *u = arg;

	while (!u->quit) {
		struct usb_functionfs_event e[4];
		ssize_t n = read(u->ep0, e, sizeof e);

		if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EIDRM && errno != ESHUTDOWN)
			break;
		for (int i = 0; n > 0 && i < n / (ssize_t)sizeof *e; i++)
			switch (e[i].type) {
			case FUNCTIONFS_ENABLE: set_enabled(u, true); break;
			case FUNCTIONFS_DISABLE:
			case FUNCTIONFS_UNBIND: set_enabled(u, false); break;
			case FUNCTIONFS_SETUP: answer(u, &e[i].u.setup); tell_app(u); break;
			}
	}
	return NULL;
}

static void *data_thread(void *arg)
{
	struct usbmon *u = arg;
	uint8_t *buf = malloc(BULK_READ);

	while (buf && !u->quit) {
		ssize_t n;

		pthread_mutex_lock(&u->lock);
		while (!u->enabled && !u->quit)
			pthread_cond_wait(&u->enabled_cond, &u->lock);
		pthread_mutex_unlock(&u->lock);
		if (u->quit)
			break;
		n = read(u->bulk, buf, BULK_READ);
		if (n <= 0) {
			/* The cable went, and the other thread hasn't heard yet. */
			if (n < 0 && errno != EINTR)
				usleep(5000);
			continue;
		}
		pthread_mutex_lock(&u->lock);
		dl_feed(u->dl, buf, n);
		pthread_mutex_unlock(&u->lock);
		tell_app(u);
	}
	free(buf);
	return NULL;
}

/* --- the source ----------------------------------------------------------- */

static bool look(struct usbmon *u)
{
	bool was = u->s.live, news = false;
	struct frame f;

	pthread_mutex_lock(&u->lock);
	u->s.live = u->running && u->enabled && dl_state(u->dl) == DL_ON;
	if (u->s.live && dl_picture(u->dl, &f)) {
		u->pic = f;
		u->s.frames++;
		u->pic.serial = u->s.frames;
		news = true;
	}
	pthread_mutex_unlock(&u->lock);
	/* No picture yet in a new mode. */
	if (!u->pic.data)
		u->s.live = false;
	if (!u->s.live)
		u->pic.data = NULL;
	return news || was != u->s.live;
}

static bool tick(struct source *s)
{
	s->next_ms = FAR;
	return look((struct usbmon *)s);
}

static int wait_for(struct source *s, short *events)
{
	*events = POLLIN;
	return ((struct usbmon *)s)->event;
}

static bool ready(struct source *s, short revents)
{
	struct usbmon *u = (struct usbmon *)s;
	uint64_t n;

	(void)revents;
	(void)!read(u->event, &n, sizeof n);
	look(u);
	/* The words may have changed too. */
	return true;
}

/*
 * The picture is read while more of it may arrive. That can show half a
 * change, never a wrong one for long: what arrives counts as the next change.
 */
static const struct frame *frame(struct source *s)
{
	struct usbmon *u = (struct usbmon *)s;

	return s->live ? &u->pic : NULL;
}

static void done(struct source *s)
{
	(void)s;
}

static void set_mode(struct source *s, int preset)
{
	struct usbmon *u = (struct usbmon *)s;
	uint8_t e[EDID_USB_SIZE];

	/* The computer reads it when the device is plugged in: the app does that again. */
	edid_build_usb(preset, e);
	pthread_mutex_lock(&u->lock);
	dl_set_edid(u->dl, e, sizeof e);
	pthread_mutex_unlock(&u->lock);
}

static void rest(struct source *s)
{
	/* It has to follow what the computer sends, or its picture would have holes. */
	(void)s;
}

static void close_it(struct source *s)
{
	usbmon_detach((struct usbmon *)s);
}

static void words(struct source *s, struct words *w)
{
	struct usbmon *u = (struct usbmon *)s;
	enum dl_state st;
	bool enabled;

	*w = (struct words){ .title = "Waiting for the computer" };
	switch (u->hid->state) {
	case HID_OFF:
	case HID_STARTING:
		w->title = "Starting the USB monitor";
		strcpy(w->line[0], "It needs root to make a USB device.");
		return;
	case HID_FAILED:
		w->title = "No USB monitor";
		w->trouble = true;
		snprintf(w->line[0], sizeof w->line[0], "%.52s", u->hid->error);
		strcpy(w->line[1], "Press 6 to try again.");
		return;
	case HID_HOST_SWITCH:
		w->title = "Set side switch to Slave";
		w->trouble = true;
		strcpy(w->line[0], "The right USB-C port is off while it's on Host.");
		return;
	case HID_NO_CABLE:
		w->title = "Plug in the USB cable";
		strcpy(w->line[0], "From the computer to the right USB-C port.");
		return;
	case HID_ASLEEP:
		w->title = "The computer is asleep";
		strcpy(w->line[0], "Press 4, then a key, to wake it.");
		return;
	case HID_READY:
		break;
	}
	pthread_mutex_lock(&u->lock);
	st = dl_state(u->dl);
	enabled = u->enabled;
	pthread_mutex_unlock(&u->lock);
	if (enabled && st == DL_BLANK) {
		w->title = "The computer turned this screen off";
		strcpy(w->line[0], "Press 4, then a key, to wake it.");
	} else if (enabled && st == DL_BAD_MODE) {
		w->title = "Can't show this mode";
		w->trouble = true;
		strcpy(w->line[0], "Set this screen to 1280x720 on the computer.");
	} else {
		strcpy(w->line[0], "Windows may take a minute to add its driver.");
		strcpy(w->line[1], "A Mac needs the DisplayLink Manager app.");
		strcpy(w->line[2], "The BIOS can't be shown this way.");
	}
}

static void wake(int sig)
{
	(void)sig;
}

void usbmon_init(struct usbmon *u, int preset, const struct hid *hid)
{
	struct sigaction sa = { .sa_handler = wake };

	*u = (struct usbmon){
		.s = {
			.tick = tick, .wait = wait_for, .ready = ready, .frame = frame, .done = done,
			.words = words, .set_mode = set_mode, .rest = rest, .close = close_it,
		},
		.hid = hid, .ep0 = -1, .bulk = -1,
	};
	pthread_mutex_init(&u->lock, NULL);
	pthread_cond_init(&u->enabled_cond, NULL);
	u->event = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	u->dl = dl_new();
	if (!u->dl || u->event < 0) {
		fprintf(stderr, "zerokvm: no memory for the USB monitor\n");
		exit(1);
	}
	/* Without SA_RESTART, so that it ends a thread's read. */
	sigaction(SIGUSR1, &sa, NULL);
	set_mode(&u->s, preset);
}

void usbmon_attach(struct usbmon *u, int ep0, int bulk)
{
	usbmon_detach(u);
	u->ep0 = ep0;
	u->bulk = bulk;
	u->quit = false;
	u->enabled = false;
	dl_reset(u->dl);
	if (pthread_create(&u->control, NULL, control_thread, u) != 0)
		return;
	if (pthread_create(&u->data, NULL, data_thread, u) != 0) {
		u->data = u->control;	/* joined once below */
	}
	u->running = true;
	u->s.next_ms = 0;
}

static void end_thread(struct usbmon *u, pthread_t t)
{
	struct timespec until;

	do {
		pthread_mutex_lock(&u->lock);
		pthread_cond_broadcast(&u->enabled_cond);
		pthread_mutex_unlock(&u->lock);
		/* Again and again: one could arrive just before the read starts. */
		pthread_kill(t, SIGUSR1);
		clock_gettime(CLOCK_REALTIME, &until);
		until.tv_nsec += 10 * 1000000;
		if (until.tv_nsec >= 1000000000) {
			until.tv_nsec -= 1000000000;
			until.tv_sec++;
		}
	} while (pthread_timedjoin_np(t, NULL, &until) != 0);
}

void usbmon_detach(struct usbmon *u)
{
	if (u->running) {
		u->quit = true;
		end_thread(u, u->data);
		if (!pthread_equal(u->control, u->data))
			end_thread(u, u->control);
		u->running = false;
	}
	if (u->ep0 >= 0)
		close(u->ep0);
	if (u->bulk >= 0)
		close(u->bulk);
	u->ep0 = u->bulk = -1;
	u->enabled = false;
	u->s.live = false;
	u->pic.data = NULL;
	u->s.next_ms = 0;
}
