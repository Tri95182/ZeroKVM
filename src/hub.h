/*
 * The one place a picture comes from, for all who look at it: this screen
 * and the web page. It runs the picked source while anyone looks.
 */
#pragma once
#include "adapter.h"
#include "hdmi.h"
#include "usbmon.h"

/* The C790, as a USB monitor, the demo picture, an HDMI-to-USB adapter. The settings file has the numbers. */
enum pick { FROM_HDMI, FROM_USB, FROM_DEMO, FROM_ADAPTER };

struct hub {
	struct hdmi hdmi;
	struct usbmon usb;
	struct adapter adapter;
	enum pick pick;
	struct source *now;
	bool screen, web;	/* who looks */
};

void hub_init(struct hub *h, enum pick pick, int preset, const struct hid *hid);
void hub_pick(struct hub *h, enum pick pick, int preset);
/* Who looks from now on. With nobody left the source rests. */
void hub_watch(struct hub *h, bool screen, bool web);
static inline bool hub_busy(const struct hub *h)
{
	return h->screen || h->web;
}
