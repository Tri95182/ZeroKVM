#include "control.h"

#include <math.h>

static bool change(struct control *c, enum owner who)
{
	if (c->owner == who)
		return false;
	hid_release(c->hid);
	c->owner = who;
	c->rest_x = c->rest_y = 0;
	return true;
}

bool control_take(struct control *c, enum owner who)
{
	return change(c, who);
}

bool control_leave(struct control *c, enum owner who)
{
	return c->owner == who && change(c, NOBODY);
}

static int step(double *left)
{
	double v = trunc(*left);

	v = v > 127 ? 127 : v < -127 ? -127 : v;
	*left -= v;
	return v;
}

void control_point(struct control *c, double x, double y, int wheel, int w, int h)
{
	x = x < 0 ? 0 : x > 1 ? 1 : x;
	y = y < 0 ? 0 : y > 1 ? 1 : y;
	if (c->normal) {
		c->rest_x += (x - c->x) * w;
		c->rest_y += (y - c->y) * h;
		/* At least one report, for the buttons and the wheel. */
		do {
			int dx = step(&c->rest_x), dy = step(&c->rest_y);

			hid_move(c->hid, dx, dy, wheel);
			wheel = 0;
		} while (fabs(c->rest_x) >= 1 || fabs(c->rest_y) >= 1);
	} else {
		hid_mouse(c->hid, x, y, wheel);
	}
	c->x = x;
	c->y = y;
}
