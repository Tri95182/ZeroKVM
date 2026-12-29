/*
 * The USB monitor as a source: the computer's DisplayLink driver sends its
 * picture over the same cable as the keyboard goes out. The root helper
 * (usb_helper.c) makes the USB device and hands its two files over; all that
 * comes from the computer is read here, without root.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once
#include <pthread.h>
#include <stdatomic.h>
#include "dl.h"
#include "hid.h"
#include "source.h"

struct usbmon {
	struct source s;
	const struct hid *hid;		/* for what the cable is doing */
	struct dl *dl;
	struct frame pic;
	int ep0, bulk, event;
	bool running;
	pthread_t control, data;
	/* shared with the two threads */
	pthread_mutex_t lock;		/* dl */
	pthread_cond_t enabled_cond;
	bool enabled;
	atomic_bool quit;
};

void usbmon_init(struct usbmon *u, int preset, const struct hid *hid);
/* The helper made the device: these files are ours now. */
void usbmon_attach(struct usbmon *u, int ep0, int bulk);
/* It is gone. */
void usbmon_detach(struct usbmon *u);
