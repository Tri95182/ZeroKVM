#include "hdmi.h"
#include "edid.h"

#include <stdio.h>
#include <string.h>

#define CAP(src) (&((struct hdmi *)(src))->cap)

static bool update(struct source *s, bool news)
{
	const struct capture *c = CAP(s);

	s->live = c->state == CAP_STREAMING;
	s->absent = c->state == CAP_NO_DEVICE;
	s->hz = c->hz;
	s->frames = c->frames;
	s->next_ms = c->next_tick_ms;
	return news;
}

static bool tick(struct source *s)
{
	return update(s, cap_tick(CAP(s)));
}

static int wait_for(struct source *s, short *events)
{
	*events = cap_events(CAP(s));
	return *events ? CAP(s)->fd : -1;
}

static bool ready(struct source *s, short revents)
{
	return update(s, cap_ready(CAP(s), revents));
}

static const struct frame *frame(struct source *s)
{
	return cap_frame(CAP(s));
}

static void done(struct source *s)
{
	cap_frame_done(CAP(s));
}

static void set_mode(struct source *s, int preset)
{
	cap_set_preset(CAP(s), preset);
	update(s, true);
}

static void rest(struct source *s)
{
	cap_stop(CAP(s));
	update(s, true);
}

static void close_it(struct source *s)
{
	cap_close(CAP(s));
	update(s, true);
}

static void say(struct words *w, const char *a, const char *b, const char *c)
{
	snprintf(w->line[0], sizeof w->line[0], "%s", a);
	snprintf(w->line[1], sizeof w->line[1], "%s", b);
	snprintf(w->line[2], sizeof w->line[2], "%s", c);
}

static void words(struct source *s, struct words *w)
{
	const struct capture *cap = CAP(s);
	char buf[64];

	*w = (struct words){ .title = "Starting" };
	switch (cap->state) {
	case CAP_NO_DEVICE:
		w->title = "No HDMI adapter";
		w->trouble = true;
		switch (cap->hint) {
		case HINT_CAMERA_MODE:
		case HINT_NONE:
			say(w, "The camera port isn't set up for HDMI.",
			    "In the Terminal, run this and restart:", "sudo zerokvm-setup on");
			break;
		case HINT_CHIP_SILENT:
			say(w, "The port is set up, but the adapter",
			    "doesn't answer. Power off, then check", "both ends of the ribbon cable.");
			break;
		case HINT_MEDIA_CONTROLLER:
			say(w, "The driver is in media-controller mode.",
			    "In the Terminal, run this and restart:", "sudo zerokvm-setup on");
			break;
		}
		break;
	case CAP_NO_CABLE:
		w->title = "Plug in an HDMI cable";
		say(w, "The adapter is ready.", "", "");
		break;
	case CAP_NO_SIGNAL:
		w->title = "Waiting for a picture";
		say(w, "The computer may be asleep, or still",
		    "finding this screen. Wake it up, or", "choose this display on it.");
		break;
	case CAP_UNSUPPORTED:
		w->title = "Can't show this mode";
		w->trouble = true;
		snprintf(buf, sizeof buf, "The computer sends %dx%d.", cap->w, cap->h);
		say(w, cap->w > 0 ? buf : "The computer sends a mode that is too big.",
		    "Set it to 1280x720 at 60 Hz.", "");
		break;
	case CAP_NO_FRAMES:
		w->title = "Signal, but no picture";
		w->trouble = true;
		snprintf(buf, sizeof buf, "The computer sends %dx%d at %.0f Hz.", cap->w, cap->h, cap->hz);
		say(w, buf, "If that is over 1080p at 50 Hz, lower it.", "If not, check the ribbon cable.");
		break;
	case CAP_FAILED:
		w->title = "Capture failed";
		w->trouble = true;
		say(w, cap->error, "Trying again.", "");
		break;
	case CAP_STREAMING:
		break;
	}
}

void hdmi_init(struct hdmi *h, int preset, bool demo)
{
	h->s = (struct source){
		.tick = tick, .wait = wait_for, .ready = ready, .frame = frame, .done = done,
		.words = words, .set_mode = set_mode, .rest = rest, .close = close_it,
	};
	cap_init(&h->cap, preset, demo);
}
