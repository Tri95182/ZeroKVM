/*
 * Who controls the computer: the device's own keys, or a phone or laptop on
 * the web page. One at a time, and the newest to ask gets it. Whatever the
 * one before still held down is let go first.
 */
#pragma once
#include "hid.h"

enum owner { NOBODY, DEVICE, WEB };

struct control {
	struct hid *hid;
	enum owner owner;
	bool normal;		/* send how far the mouse moved, not where it is */
	double x, y;		/* the pointer, 0 to 1 across the computer's screen */
	double rest_x, rest_y;	/* parts of a step not sent yet */
};

/* Both return true if the owner changed. */
bool control_take(struct control *c, enum owner who);
bool control_leave(struct control *c, enum owner who);
/* Move the pointer there, with the buttons in hid->buttons, on a screen of w by h. */
void control_point(struct control *c, double x, double y, int wheel, int w, int h);
