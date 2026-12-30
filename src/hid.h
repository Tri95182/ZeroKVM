/*
 * Keyboard and mouse for the computer, over USB or Bluetooth.
 *
 * The app turns key presses into USB reports and sends them to a helper
 * that runs as root (usb_helper.c). The helper owns the USB gadget and lives
 * only as long as the app's end of the socket: however the app ends, the
 * computer sees the keyboard unplugged and lets go of every key.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include "bt.h"

enum hid_state {
	HID_OFF,		/* never started, or stopped */
	HID_STARTING,		/* waiting for root, or for the gadget */
	HID_FAILED,		/* no root, or no USB controller; see error */
	HID_HOST_SWITCH,	/* the side switch is on Host */
	HID_NO_CABLE,		/* ready, no computer on the cable */
	HID_ASLEEP,		/* the computer sleeps; a key wakes it */
	HID_READY,
};

struct hid {
	struct bt *bt;		/* if set, reports go there and not over USB */
	int fd;
	pid_t child;
	bool monitor;		/* the device is a USB monitor too */
	int ep0, bulk;		/* its files, from the helper; -1, or for usbmon_attach() */
	enum hid_state state;
	char error[80];
	/* what is held down now */
	uint8_t mods, latched;
	struct { int code; uint8_t usage; bool shift; } held[6];
	bool fn, alt_as_super;
	uint8_t buttons;
	bool moving;		/* the last report went to the normal mouse */
	struct { uint16_t code; char ch; } sym[64];
	int nsym;
};

#define KEYBOARD_REPORT 8
#define MOUSE_REPORT 6
#define MOVE_REPORT 4

void hid_init(struct hid *h);
/* How far reports get, by the way they go now. */
enum hid_state hid_state(const struct hid *h);
/* Make the USB device, unless it is there. Another kind than before replaces it. */
void hid_start(struct hid *h, bool monitor);
void hid_stop(struct hid *h);
/* A child ended: clean up if it was the helper. */
void hid_reap(struct hid *h);
/* The helper said something, or went away. Returns true if the state changed. */
bool hid_ready(struct hid *h);
bool hid_switch_on_host(void);
/* Look at the side switch. Returns true if the state changed. */
bool hid_tick(struct hid *h);

/* A key of the device's keyboard, down or up. */
void hid_key(struct hid *h, int code, bool down);
void hid_ctrl_alt_del(struct hid *h);
/* The pointer's place, 0 to 1 across the computer's screen, and the wheel. */
void hid_mouse(struct hid *h, double x, double y, int wheel);
/* A normal mouse: how far it moved, -127 to 127. For a computer that ignores the other one. */
void hid_move(struct hid *h, int dx, int dy, int wheel);
/* A key by its USB usage, from the phone page. */
void hid_usage(struct hid *h, int usage, bool down);
/* Let go of everything. */
void hid_release(struct hid *h);

/* The root side: runs on the socket on stdin until it closes. */
int usb_helper_main(bool monitor);
