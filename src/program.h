/*
 * The programs beside the app: zerokvm-web and zerokvm-bt. Each is a child
 * with one end of a socket pair as file descriptor 3, and ends when the
 * other end closes. Messages are packets of text, with tabs between fields.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

struct program {
	int fd;			/* -1 while it doesn't run */
	pid_t child;
	char error[96];		/* why it doesn't run */
};

/* `suffix` comes after the app's own path; the variable `env` can name another file. */
bool program_start(struct program *p, const char *suffix, const char *env);
void program_stop(struct program *p);
/* A child ended: clean up if it was this one. */
void program_reap(struct program *p);
bool program_say(struct program *p, const char *m);
/*
 * The next message, with the word cut off at its tab and `fields` after it
 * ("" if there are none). 0: nothing now. -1: it is gone, and the socket closed.
 */
int program_read(struct program *p, char *buf, size_t size, char **fields);
/* Copy a field, up to its tab, as plain ASCII: the fonts have no more. Returns the next one, or "". */
const char *field(char *out, size_t size, const char *from);
