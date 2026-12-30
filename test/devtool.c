/*
 * Test helper for the emulator: a uinput keyboard and vivid's controls.
 *   devtool keys            reads key codes from the FIFO /tmp/keys, one per line
 *   devtool ctrl NODE NAME VALUE
 *   devtool edid NODE       prints the EDID that the driver holds
 *   devtool watch           prints what each USB or Bluetooth input device types and points (the "computer")
 *   devtool shell PROGRAM   run it with a Gh0st shell link; "pause" and "resume"
 *                           on the FIFO /tmp/shell, what it answers on stdout
 */
#include <fcntl.h>
#include <linux/uinput.h>
#include <linux/v4l2-dv-timings.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static void emit(int fd, int type, int code, int value)
{
	struct input_event e = { .type = type, .code = code, .value = value };

	if (write(fd, &e, sizeof e) != sizeof e)
		perror("uinput");
}

int main(int argc, char **argv)
{
	if (argc < 2)
		return 2;
	if (!strcmp(argv[1], "keys")) {
		struct uinput_setup us = { .id = { .bustype = BUS_VIRTUAL }, .name = "test keyboard" };
		int fd = open("/dev/uinput", O_WRONLY), code;
		FILE *f;

		ioctl(fd, UI_SET_EVBIT, EV_KEY);
		for (int i = 1; i < 0x1a0; i++)
			ioctl(fd, UI_SET_KEYBIT, i);
		ioctl(fd, UI_DEV_SETUP, &us);
		if (ioctl(fd, UI_DEV_CREATE) < 0) {
			perror("uinput");
			return 1;
		}
		for (;;) {
			f = fopen("/tmp/keys", "r");
			char word[16];

			/* "30" taps, "+30" presses, "-30" lets go */
			while (f && fscanf(f, "%15s", word) == 1) {
				code = abs(atoi(word));
				if (word[0] != '-') {
					emit(fd, EV_KEY, code, 1);
					emit(fd, EV_SYN, 0, 0);
				}
				if (word[0] != '+') {
					emit(fd, EV_KEY, code, 0);
					emit(fd, EV_SYN, 0, 0);
				}
			}
			if (f)
				fclose(f);
		}
	}
	if (!strcmp(argv[1], "shell") && argc > 2) {
		int s[2], in = open("/tmp/shell", O_RDWR);
		char num[8], m[256];

		setvbuf(stdout, NULL, _IOLBF, 0);
		socketpair(AF_UNIX, SOCK_SEQPACKET, 0, s);
		if (fork() == 0) {
			snprintf(num, sizeof num, "%d", s[1]);
			setenv("GH0ST_SHELL_FD", num, 1);
			close(s[0]);
			execlp(argv[2], argv[2], (char *)NULL);
			_exit(127);
		}
		close(s[1]);
		send(s[0], "hello\t5\tkeys", 12, 0);
		for (;;) {
			struct pollfd p[2] = { { s[0], POLLIN, 0 }, { in, POLLIN, 0 } };
			ssize_t n;

			poll(p, 2, -1);
			if (p[0].revents) {
				n = recv(s[0], m, sizeof m - 1, 0);
				if (n <= 0)
					return 0;
				m[n] = 0;
				printf("app: %s\n", m);
			}
			if (p[1].revents && (n = read(in, m, sizeof m - 1)) > 1)
				send(s[0], m, n - 1, 0);
		}
	}
	if (!strcmp(argv[1], "watch")) {
		struct pollfd p[32];
		int n = 0;

		setvbuf(stdout, NULL, _IOLBF, 0);
		for (int i = 0; i < 32; i++) {
			char path[32], name[80] = "";
			struct input_id id = { 0 };
			int f;

			snprintf(path, sizeof path, "/dev/input/event%d", i);
			f = open(path, O_RDONLY);
			if (f < 0)
				continue;
			ioctl(f, EVIOCGID, &id);
			ioctl(f, EVIOCGNAME(sizeof name), name);
			if (id.bustype != BUS_USB && id.bustype != BUS_BLUETOOTH) {
				close(f);
				continue;
			}
			printf("device %s\n", name);
			p[n].fd = f;
			p[n++].events = POLLIN;
		}
		printf("watching %d\n", n);
		while (n && poll(p, n, -1) > 0)
			for (int i = 0; i < n; i++) {
				struct input_event e;

				if (p[i].revents & POLLIN && read(p[i].fd, &e, sizeof e) == sizeof e &&
				    (e.type == EV_KEY || e.type == EV_ABS || e.type == EV_REL) && e.value != 2)
					printf("%s %d %d\n", e.type == EV_KEY ? "key" :
					       e.type == EV_ABS ? "abs" : "rel", e.code, e.value);
				else if (p[i].revents & (POLLHUP | POLLERR)) {
					printf("unplugged\n");
					p[i].fd = -1;
				}
			}
	}
	if (argc < 3)
		return 2;
	int fd = open(argv[2], O_RDWR);

	if (!strcmp(argv[1], "ctrl")) {
		struct v4l2_query_ext_ctrl q = { .id = V4L2_CTRL_FLAG_NEXT_CTRL };

		for (; ioctl(fd, VIDIOC_QUERY_EXT_CTRL, &q) == 0; q.id |= V4L2_CTRL_FLAG_NEXT_CTRL) {
			struct v4l2_control c = { .id = q.id };

			if (argc == 3) {
				ioctl(fd, VIDIOC_G_CTRL, &c);
				printf("%s = %d (%lld..%lld)\n", q.name, c.value, q.minimum, q.maximum);
			} else if (!strcmp(q.name, argv[3])) {
				c.value = atoi(argv[4]);
				if (ioctl(fd, VIDIOC_S_CTRL, &c) < 0)
					perror(argv[3]);
				return 0;
			}
		}
		return argc != 3;
	}
	if (!strcmp(argv[1], "edid")) {
		static unsigned char b[256];
		struct v4l2_edid e = { .blocks = 2, .edid = b };

		if (ioctl(fd, VIDIOC_G_EDID, &e) < 0) {
			perror("no edid");
			return 0;
		}
		printf("edid blocks=%d product=%02x%02x\n", e.blocks, b[11], b[10]);
		return 0;
	}
	return 2;
}
