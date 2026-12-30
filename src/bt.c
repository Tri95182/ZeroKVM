#include "bt.h"

#include <stdio.h>
#include <string.h>

void bt_init(struct bt *b)
{
	*b = (struct bt){ .p.fd = -1 };
}

void bt_start(struct bt *b)
{
	struct program p = b->p;

	if (p.fd >= 0)
		return;
	*b = (struct bt){ .p = p };
	b->state = program_start(&b->p, "-bt", "ZEROKVM_BT") ? BT_STARTING : BT_FAILED;
}

void bt_stop(struct bt *b)
{
	program_stop(&b->p);
	b->state = BT_OFF;
	b->ask = ASK_NONE;
}

static int place(const char *word, const char *const list[], int n)
{
	for (int i = 0; i < n; i++)
		if (!strcmp(word, list[i]))
			return i;
	return -1;
}

bool bt_read(struct bt *b)
{
	static const char *const states[] = { "off", "idle", "waiting", "pairing", "connected", "ready" };
	static const char *const asks[] = { "none", "confirm", "show", "enter", "allow" };
	char s[512], word[16], *f;
	const char *next;
	bool news = false;
	int r, i;

	while (b->p.fd >= 0 && (r = program_read(&b->p, s, sizeof s, &f)) != 0) {
		if (r < 0) {
			if (!b->p.error[0])
				snprintf(b->p.error, sizeof b->p.error, "The Bluetooth program stopped.");
			b->state = BT_FAILED;
			b->ask = ASK_NONE;
			return true;
		}
		if (!strcmp(s, "state")) {
			next = field(word, sizeof word, f);
			i = place(word, states, 6);
			if (i < 0)
				continue;
			b->state = BT_NO_RADIO + i;
			field(b->name, sizeof b->name, next);
		} else if (!strcmp(s, "ask")) {
			next = field(word, sizeof word, f);
			i = place(word, asks, 5);
			if (i < 0)
				continue;
			b->ask = i;
			field(b->who, sizeof b->who, field(b->code, sizeof b->code, next));
		} else if (!strcmp(s, "failed")) {
			field(b->p.error, sizeof b->p.error, f);
		} else {
			continue;
		}
		news = true;
	}
	return news;
}

void bt_report(struct bt *b, const uint8_t *m, int n)
{
	char s[32];
	int at = snprintf(s, sizeof s, "report\t%c\t", m[0]);

	for (int i = 1; i < n && at + 2 < (int)sizeof s; i++)
		at += snprintf(s + at, sizeof s - at, "%02x", m[i]);
	program_say(&b->p, s);
}

void bt_pair(struct bt *b, bool on)
{
	program_say(&b->p, on ? "pair\t1" : "pair\t0");
}

void bt_answer(struct bt *b, bool yes)
{
	program_say(&b->p, yes ? "answer\t1" : "answer\t0");
}

void bt_code(struct bt *b, const char *code)
{
	char s[24];

	snprintf(s, sizeof s, "code\t%s", code);
	program_say(&b->p, s);
}

void bt_forget(struct bt *b)
{
	program_say(&b->p, "forget");
}
