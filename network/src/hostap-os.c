/*
 * hostap-os.c - os_* implementations for the vendored hostap
 * control-interface client (network/vendor/hostap/src/common/wpa_ctrl.c).
 *
 * This file is Urados-authored (Apache-2.0). It implements just the
 * subset of the upstream hostap os_* portability API that wpa_ctrl.c
 * calls in its Unix-socket configuration, as thin wrappers over libc
 * and POSIX. The upstream os_unix.c implementations are BSD-licensed;
 * these equivalents were written for Urados so the vendored client can
 * be linked without importing the rest of the hostap tree.
 */
#include "os.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

void *os_malloc(size_t size)
{
	return malloc(size);
}

#ifndef UINIT_EMBEDDED_HOSTAP
void *os_zalloc(size_t size)
{
	void *p = malloc(size);

	if (p)
		memset(p, 0, size);
	return p;
}
#endif

void os_free(void *ptr)
{
	free(ptr);
}

char *os_strdup(const char *s)
{
	return strdup(s);
}

#ifndef UINIT_EMBEDDED_HOSTAP
size_t os_strlcpy(char *dest, const char *src, size_t siz)
{
	size_t src_len = strlen(src);

	if (siz > 0) {
		size_t copy = src_len < siz - 1 ? src_len : siz - 1;

		memcpy(dest, src, copy);
		dest[copy] = '\0';
	}
	return src_len;
}
#endif

size_t os_strlen(const char *s)
{
	return strlen(s);
}

int os_strncmp(const char *a, const char *b, size_t n)
{
	return strncmp(a, b, n);
}

const char *os_strchr(const char *s, int c)
{
	return strchr(s, c);
}

void *os_memcpy(void *dest, const void *src, size_t n)
{
	return memcpy(dest, src, n);
}

void *os_memset(void *dest, int val, size_t n)
{
	return memset(dest, val, n);
}

int os_memcmp(const void *a, const void *b, size_t n)
{
	return memcmp(a, b, n);
}

int os_snprintf(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap;
	int res;

	va_start(ap, fmt);
	res = vsnprintf(buf, size, fmt, ap);
	va_end(ap);
	return res;
}

int os_snprintf_error(size_t size, int res)
{
	return res < 0 || (size_t)res >= size;
}

#ifndef UINIT_EMBEDDED_HOSTAP
void os_sleep(os_time_t sec, os_time_t usec)
{
	struct timespec ts;

	ts.tv_sec = sec;
	ts.tv_nsec = usec * 1000L;
	while (nanosleep(&ts, &ts) < 0 && ts.tv_sec >= 0) {
		/* Retry with the remainder after EINTR. */
		if (ts.tv_sec == 0 && ts.tv_nsec == 0)
			break;
	}
}

int os_get_reltime(struct os_reltime *t)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
		return -1;
	t->sec = ts.tv_sec;
	t->usec = ts.tv_nsec / 1000;
	return 0;
}
#endif

int os_reltime_before(const struct os_reltime *a, const struct os_reltime *b)
{
	if (a->sec != b->sec)
		return a->sec < b->sec;
	return a->usec < b->usec;
}

void os_reltime_sub(const struct os_reltime *a, const struct os_reltime *b,
		    struct os_reltime *res)
{
	res->sec = a->sec - b->sec;
	res->usec = a->usec - b->usec;
	if (res->usec < 0) {
		res->sec--;
		res->usec += 1000000;
	}
}

int os_reltime_expired(const struct os_reltime *now,
		       const struct os_reltime *ts, os_time_t timeout_sec)
{
	struct os_reltime diff;

	os_reltime_sub(now, ts, &diff);
	return diff.sec >= timeout_sec;
}
