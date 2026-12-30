#define _GNU_SOURCE
#include "program.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static bool fail(struct program *p, const char *why)
{
	snprintf(p->error, sizeof p->error, "%s", why);
	return false;
}

bool program_start(struct program *p, const char *suffix, const char *env)
{
	const char *given = getenv(env);
	char path[300];
	ssize_t n;
	int s[2];

	program_stop(p);
	if (p->child > 0) {
		/* The last one is still closing its port. It has nothing to save. */
		kill(p->child, SIGKILL);
		waitpid(p->child, NULL, 0);
		p->child = 0;
	}
	p->error[0] = 0;
	if (given && *given) {
		snprintf(path, sizeof path, "%s", given);
	} else {
		n = readlink("/proc/self/exe", path, sizeof path - 16);
		if (n <= 0)
			return fail(p, strerror(errno));
		snprintf(path + n, sizeof path - n, "%s", suffix);
	}
	if (access(path, X_OK) < 0) {
		snprintf(p->error, sizeof p->error, "The program zerokvm%s is missing.", suffix);
		return false;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, s) < 0)
		return fail(p, strerror(errno));
	p->child = fork();
	if (p->child == 0) {
		sigset_t none;

		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		signal(SIGUSR1, SIG_DFL);
		if (s[1] == 3)
			fcntl(3, F_SETFD, 0);
		else
			dup2(s[1], 3);
		execl(path, path, (char *)NULL);
		_exit(127);
	}
	close(s[1]);
	if (p->child < 0) {
		close(s[0]);
		return fail(p, strerror(errno));
	}
	p->fd = s[0];
	return program_say(p, "hello\t1");
}

void program_stop(struct program *p)
{
	if (p->fd >= 0)
		close(p->fd);
	p->fd = -1;
	program_reap(p);
}

void program_reap(struct program *p)
{
	if (p->child > 0 && waitpid(p->child, NULL, WNOHANG) != 0)
		p->child = 0;
}

bool program_say(struct program *p, const char *m)
{
	return p->fd >= 0 && send(p->fd, m, strlen(m), MSG_NOSIGNAL | MSG_DONTWAIT) > 0;
}

int program_read(struct program *p, char *buf, size_t size, char **fields)
{
	ssize_t n = p->fd >= 0 ? recv(p->fd, buf, size - 1, MSG_DONTWAIT) : 0;

	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return 0;
	if (n <= 0) {
		program_stop(p);
		return -1;
	}
	buf[n] = 0;
	*fields = strchr(buf, '\t');
	if (*fields)
		*(*fields)++ = 0;
	else
		*fields = buf + n;
	return 1;
}

const char *field(char *out, size_t size, const char *from)
{
	size_t n = 0;

	for (; *from && *from != '\t'; from++) {
		if ((*from & 0xc0) == 0x80)	/* the rest of a character already shown as ? */
			continue;
		if (n + 1 < size)
			out[n++] = *from >= ' ' && *from < 127 ? *from : '?';
	}
	out[n] = 0;
	return *from ? from + 1 : from;
}
