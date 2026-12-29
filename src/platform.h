/*
 * Everything that depends on the device or its OS: the panel, the keyboard,
 * and the Gh0st OS shell link. On M5's stock OS the link is absent and every
 * link call does nothing.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SCREEN_W 320
#define SCREEN_H 170

struct panel {
	int fd, stride;
	uint8_t *map;
	uint32_t len;
	uint16_t shown[SCREEN_W * SCREEN_H];
	bool stale;	/* what is on the panel is unknown: write every row */
};

bool panel_open(struct panel *p);
/* Send the rows that changed. Returns how many. */
int panel_show(struct panel *p, const uint16_t *pix);
void panel_close(struct panel *p);

int keyboard_open(void);
/* Next key event: 1 with a code and 0 up, 1 down or 2 repeat; 0 for none, -1 if the keyboard is gone. */
int keyboard_read(int fd, int *code, int *value);

enum link_msg { LINK_NONE, LINK_OTHER, LINK_PAUSE, LINK_RESUME, LINK_GONE };
int link_open(void);
void link_send(int fd, const char *msg);
enum link_msg link_read(int fd);
