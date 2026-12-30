/*
 * The link to `zerokvm-bt`, the Bluetooth keyboard and mouse. It takes the
 * same reports as the USB helper. docs/bt-link.md has the messages.
 */
#pragma once
#include <stdint.h>
#include "program.h"

enum bt_state { BT_OFF, BT_STARTING, BT_FAILED, BT_NO_RADIO, BT_IDLE, BT_WAITING, BT_PAIRING, BT_CONNECTED, BT_READY };
enum bt_ask { ASK_NONE, ASK_CONFIRM, ASK_SHOW, ASK_ENTER, ASK_ALLOW };

struct bt {
	struct program p;
	enum bt_state state;
	char name[48];		/* the computer's, or while pairing this device's */
	enum bt_ask ask;
	char code[8], who[48];	/* what it asks about */
};

void bt_init(struct bt *b);
void bt_start(struct bt *b);
void bt_stop(struct bt *b);
/* Read what it said. True if anything changed. */
bool bt_read(struct bt *b);
/* A report as for the USB helper: a letter, then its bytes. */
void bt_report(struct bt *b, const uint8_t *m, int n);
void bt_pair(struct bt *b, bool on);
void bt_answer(struct bt *b, bool yes);
void bt_code(struct bt *b, const char *code);
void bt_forget(struct bt *b);
