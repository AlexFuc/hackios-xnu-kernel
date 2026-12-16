/*
 * waffle (OnePlus 12): the first program of a bring-up RAM disk, as /sbin/launchd.
 *
 * Stage A of the port runs the kernel with no iOS system. bsd_init() starts the board drivers
 * (annibale_input_init(), annibale_audio_init()) only once a root is mounted, so the drivers can
 * be tried only with a root; this program is all that root holds. It does not exit (process 1
 * exiting panics the kernel): it prints what it is running on, then every input event the
 * drivers post (touch and buttons, /dev/annibale-touch) and a line every ten seconds, until the
 * run ends (loader_return_after=, or "oem stop" from the host).
 *
 * Built static against the K90 userland's libmini (no dyld, no iOS system), like its stage0.c.
 */
#include "mini.h"

#define TOUCH_DEVICE    "/dev/annibale-touch"

struct annibale_touch {                 /* bsd/sys/annibale_input.h */
	uint64_t time;
	uint32_t type;                  /* 1 down, 2 move, 3 up, 4 button down, 5 button up */
	uint32_t finger;
	uint32_t x, y;                  /* 0..65535 across the display */
};

static long
seconds_since(const struct timeval *start)
{
	struct timeval now;

	gettimeofday(&now, NULL);
	return (long)(now.tv_sec - start->tv_sec);
}

static void
show_sysctl_string(const char *name)
{
	char value[256];
	size_t len = sizeof(value) - 1;

	if (sysctlbyname(name, value, &len, NULL, 0) == 0) {
		value[len < sizeof(value) ? len : sizeof(value) - 1] = 0;
		printf("waffle-init: %s = %s\n", name, value);
	} else {
		printf("waffle-init: %s: %s\n", name, strerror(errno));
	}
}

static void
show_sysctl_number(const char *name)
{
	uint64_t value = 0;
	size_t len = sizeof(value);

	if (sysctlbyname(name, &value, &len, NULL, 0) == 0) {
		printf("waffle-init: %s = %llu\n", name, (unsigned long long)(len == 4 ? (uint32_t)value : value));
	} else {
		printf("waffle-init: %s: %s\n", name, strerror(errno));
	}
}

/* The child: every event the input drivers post, as it comes (the read blocks until there is one). */
static void
watch_input(void)
{
	static const char *const kinds[] = { "?", "down", "move", "up", "button down", "button up" };
	struct annibale_touch t[16];
	int fd = open(TOUCH_DEVICE, O_RDONLY, 0);
	unsigned moves = 0;

	if (fd < 0) {
		printf("waffle-init: %s: %s; no input events will be shown\n", TOUCH_DEVICE, strerror(errno));
		_exit(0);
	}
	printf("waffle-init: watching %s\n", TOUCH_DEVICE);
	for (;;) {
		ssize_t n = read(fd, t, sizeof(t));

		if (n <= 0) {
			printf("waffle-init: %s read: %s\n", TOUCH_DEVICE, n < 0 ? strerror(errno) : "end");
			usleep(1000000);
			continue;
		}
		for (ssize_t i = 0; i < n / (ssize_t)sizeof(t[0]); i++) {
			const struct annibale_touch *e = &t[i];

			/* a moving finger posts every few milliseconds: one line in sixteen */
			if (e->type == 2 && (moves++ % 16) != 0) {
				continue;
			}
			printf("waffle-init: input %s finger %u at %u,%u (of 65535)\n",
			    e->type < 6 ? kinds[e->type] : "?", e->finger, e->x, e->y);
		}
	}
}

int
main(int argc, char **argv, char **envp)
{
	struct timeval start;
	int fd = open("/dev/console", O_RDWR, 0);
	pid_t child;

	(void)argc, (void)argv, (void)envp;
	if (fd >= 0) {
		dup2(fd, 0);
		dup2(fd, 1);
		dup2(fd, 2);
		if (fd > 2) {
			close(fd);
		}
	}
	gettimeofday(&start, NULL);
	printf("\nwaffle-init: process %d is running: the root is mounted and the board drivers have been started\n",
	    getpid());
	show_sysctl_string("kern.version");
	show_sysctl_string("kern.bootargs");
	show_sysctl_string("hw.machine");
	show_sysctl_number("hw.ncpu");
	show_sysctl_number("hw.memsize");

	child = fork();
	if (child == 0) {
		watch_input();
		_exit(0);
	}
	if (child < 0) {
		printf("waffle-init: fork: %s; no input events will be shown\n", strerror(errno));
	}
	for (;;) {
		usleep(10 * 1000 * 1000);
		printf("waffle-init: alive, %ld s after start\n", seconds_since(&start));
	}
	return 0;
}
