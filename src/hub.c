#include "hub.h"

static void open_source(struct hub *h, int preset)
{
	if (h->pick == FROM_USB) {
		h->now = &h->usb.s;
		h->now->set_mode(h->now, preset);
		h->now->next_ms = 0;
	} else if (h->pick == FROM_ADAPTER) {
		adapter_init(&h->adapter, preset);
		h->now = &h->adapter.s;
	} else {
		hdmi_init(&h->hdmi, preset, h->pick == FROM_DEMO);
		h->now = &h->hdmi.s;
	}
}

void hub_init(struct hub *h, enum pick pick, int preset, const struct hid *hid)
{
	usbmon_init(&h->usb, preset, hid);
	h->pick = pick;
	h->screen = true;
	h->web = false;
	open_source(h, preset);
}

void hub_pick(struct hub *h, enum pick pick, int preset)
{
	h->now->close(h->now);
	h->pick = pick;
	open_source(h, preset);
}

void hub_watch(struct hub *h, bool screen, bool web)
{
	bool was = hub_busy(h);

	h->screen = screen;
	h->web = web;
	if (was && !hub_busy(h))
		h->now->rest(h->now);
	else if (!was && hub_busy(h))
		h->now->next_ms = 0;
}
