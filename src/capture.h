/* HDMI capture through V4L2. Knows nothing about the screen or the keys. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum cap_state {
	CAP_NO_DEVICE,		/* no HDMI input node; see cap->hint */
	CAP_NO_CABLE,		/* adapter there, nothing plugged in */
	CAP_NO_SIGNAL,		/* cable there, no picture sent */
	CAP_UNSUPPORTED,	/* a mode the adapter can't take */
	CAP_NO_FRAMES,		/* mode seen, but nothing arrives */
	CAP_FAILED,		/* a driver call failed; see cap->error */
	CAP_STREAMING,
};

enum cap_hint {
	HINT_NONE,		/* nothing on the camera port */
	HINT_CAMERA_MODE,	/* the port is set up for a camera */
	HINT_CHIP_SILENT,	/* set up for HDMI, but the chip didn't answer */
	HINT_MEDIA_CONTROLLER,	/* driver runs in media-controller mode */
};

/* A UYVY picture. Valid until the next cap_ready(), cap_tick() or cap_stop(). */
struct frame {
	const uint8_t *data;
	int w, h, stride;
	bool bt709, full_range;
	bool slow_reads;	/* uncached memory: read as few rows as possible */
};

#define CAP_BUFS 4

struct capture {
	int fd;
	bool demo;
	char path[32];
	enum cap_state state;
	enum cap_hint hint;
	char error[80];
	int preset;		/* index into edid_modes */
	int w, h;		/* the mode seen last, good or not */
	double hz;
	unsigned long frames;	/* frames received since the start */
	unsigned restarts;	/* restarts since the last frame */
	int64_t last_frame_ms;
	int64_t next_tick_ms;
	/* buffers */
	bool dmabuf;
	int nbufs, held;
	struct { void *map; uint32_t len; int fd; } buf[CAP_BUFS];
	struct frame fmt;
	uint8_t *demo_pix;
	bool synced;
};

int64_t now_ms(void);
void cap_init(struct capture *c, int preset, bool demo);
/* Timed work: look for the device, the signal, a stall. Returns true if the state changed. */
bool cap_tick(struct capture *c);
/* The device node has something for us. Returns true if there is a new frame or state. */
bool cap_ready(struct capture *c, short revents);
/* What to poll the node for, 0 for nothing. */
short cap_events(const struct capture *c);
/* The newest frame, or NULL. */
const struct frame *cap_frame(struct capture *c);
void cap_frame_done(struct capture *c);
/* Ask the source for another mode: the source sees the display unplugged and back. */
void cap_set_preset(struct capture *c, int preset);
/* Stop streaming and free the buffers. cap_tick() starts it again. */
void cap_stop(struct capture *c);
/* Stop, and tell the source that the display is gone. */
void cap_close(struct capture *c);
