/*
 * The link to `zerokvm-web`, the program that phones and laptops talk to.
 * docs/web-link.md has the messages. This side copies pictures into memory
 * the two share and passes on what people do on the page.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "control.h"
#include "source.h"

#define WEB_BUFS 3

enum web_state { WEB_OFF, WEB_STARTING, WEB_UP, WEB_FAILED };

struct web {
	int fd;
	pid_t child;
	enum web_state state;
	char address[96], fingerprint[96], password[64], error[96];
	int viewers;
	/* the shared memory */
	uint8_t *mem;
	size_t size;		/* of each buffer */
	int w, h;
	enum pixels format;
	struct {
		bool out;	/* the program has it */
		uint32_t serial;
		struct rect old;	/* where it is behind the picture */
	} buf[WEB_BUFS];
	struct rect unsent;	/* what changed since the last picture sent */
	bool news;		/* the picture has to go out, changed or not */
	uint32_t serial;
	int64_t sent_ms;
	/* what was said last, so that it is said once */
	char status[320], keys[128];
	int owner;
};

/* What someone on the page did. */
struct web_msg {
	enum { WEB_TAKE, WEB_LEAVE, WEB_KEY, WEB_POINT, WEB_MOVE, WEB_RELEASE, WEB_NEWS } what;
	int n[4];
};

void web_init(struct web *w);
void web_start(struct web *w);
void web_stop(struct web *w);
/* A child ended: clean up if it was the program. */
void web_reap(struct web *w);
void web_new_password(struct web *w);
/* The next message, false if there is none. WEB_NEWS: something in struct web changed. */
bool web_read(struct web *w, struct web_msg *m);

/* A new picture came: remember what changed. */
void web_changed(struct web *w, const struct frame *f);
/* When the picture should go out: 0 now, INT64_MAX not before something else happens. */
int64_t web_due(const struct web *w, int64_t now);
void web_send(struct web *w, const struct frame *f, int64_t now);
/* These send only what differs from the last time. */
void web_status(struct web *w, const struct words *words);
void web_keys(struct web *w, enum hid_state s, const char *words);
void web_owner(struct web *w, enum owner o);
