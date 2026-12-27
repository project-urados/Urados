/*
 * util.c - logging, monotonic time, and signal setup shared by the network
 * services.
 */
#include "uinit-net.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

volatile sig_atomic_t unet_stop_requested;
const char *unet_prog = "uinit-net";

static void on_stop_signal(int sig)
{
	(void)sig;
	unet_stop_requested = 1;
}

void unet_log(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "%s: ", unet_prog);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

int64_t unet_mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Sleeps for ms milliseconds, returning early when a stop is requested. */
void unet_sleep_ms(int64_t ms)
{
	struct timespec req, rem;

	while (ms > 0 && !unet_stop_requested) {
		req.tv_sec = ms / 1000;
		req.tv_nsec = (ms % 1000) * 1000000L;
		if (nanosleep(&req, &rem) == 0)
			break;
		if (errno != EINTR)
			break;
		ms = 0;
	}
}

/* Handlers are installed without SA_RESTART so that blocking poll() and
 * nanosleep() calls return EINTR and the loops notice the stop request. */
void unet_install_signal_handlers(void)
{
	struct sigaction sa;
	int sigs[] = { SIGTERM, SIGINT, SIGHUP };
	size_t i;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_stop_signal;
	sigemptyset(&sa.sa_mask);
	for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
		sigaction(sigs[i], &sa, NULL);

	signal(SIGPIPE, SIG_IGN);
}
