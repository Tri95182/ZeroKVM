/*
 * Where a picture comes from. The C790, a USB adapter, the USB monitor and the demo picture
 * all look like this to the rest of the app, which never asks which one it has.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "frame.h"

/* Why there is no picture, for the user. */
struct words {
	bool trouble;		/* something to put right, not just a wait */
	const char *title;
	char line[3][84];
};

struct source {
	/* kept by the source */
	bool live;		/* there is a picture */
	bool absent;		/* nothing connected that could give one */
	bool whole;		/* each picture is new all over, and work to unpack: ask only for those you need */
	double hz;		/* 0 if it has no fixed rate */
	unsigned long frames;	/* so far */
	int64_t next_ms;	/* when tick() is due */

	/* Timed work. True if there is a new picture or state. */
	bool (*tick)(struct source *s);
	/* What to poll: a file and its events, or -1. */
	int (*wait)(struct source *s, short *events);
	bool (*ready)(struct source *s, short revents);
	/* The newest picture, or NULL. Call done() after reading it. */
	const struct frame *(*frame)(struct source *s);
	void (*done)(struct source *s);
	void (*words)(struct source *s, struct words *w);
	/* Ask the computer for another mode, by its place in edid_modes. */
	void (*set_mode)(struct source *s, int preset);
	/* Nobody looks: free what can be freed. tick() starts it again. */
	void (*rest)(struct source *s);
	void (*close)(struct source *s);
};
