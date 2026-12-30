/*
 * DisplayLink (USB 2.0, DL-1x5), the device's side: what a computer's
 * driver sends to a USB monitor, turned into a picture. It does no input or
 * output of its own, so it can be tested on any machine. Everything it is
 * given comes from the computer and is not trusted.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "frame.h"

#define DL_MAX_W 1920
#define DL_MAX_H 1080
#define DL_EDID_MAX 256
#define DL_REPLY_MAX 256

struct dl;

/* NULL if there is no memory for it. */
struct dl *dl_new(void);
void dl_free(struct dl *d);
/* The computer went away: forget the mode, the picture and any half command. */
void dl_reset(struct dl *d);
void dl_set_edid(struct dl *d, const uint8_t *edid, size_t len);

/*
 * A control request on endpoint 0, as in the USB specification.
 * For one that reads from us (request_type & 0x80): writes the reply to
 * `reply` (up to `length`, at most DL_REPLY_MAX) and returns its size.
 * For one that writes to us: `data` holds its `length` bytes; returns 0.
 * -1 for a request we don't know: the caller stalls the endpoint.
 */
int dl_control(struct dl *d, uint8_t request_type, uint8_t request, uint16_t value,
	       uint16_t index, uint16_t length, const uint8_t *data, uint8_t *reply);

/* Bytes from the bulk endpoint, cut anywhere: a command may span calls. */
void dl_feed(struct dl *d, const uint8_t *data, size_t len);

enum dl_state {
	DL_NO_MODE,		/* the driver hasn't chosen a mode */
	DL_BLANK,		/* it has, and turned the screen off */
	DL_ON,
	DL_BAD_MODE,		/* a mode bigger than we take, or a depth we lack */
};
enum dl_state dl_state(const struct dl *d);
/*
 * The picture now, in RGB565, with what changed since the last call; that
 * is then forgotten. False if not DL_ON or if nothing changed. The data stays valid
 * until dl_reset() or dl_free(), and later dl_feed() calls write to it.
 */
bool dl_picture(struct dl *d, struct frame *out);
/* Bad or unknown commands skipped so far. */
unsigned long dl_errors(const struct dl *d);
