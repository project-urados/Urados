/*
 * os.h - Urados build shim declaring the os_* portability functions that
 * the vendored hostap control-interface client (wpa_ctrl.c) references.
 *
 * This file is Urados-authored (Apache-2.0), NOT part of upstream hostap.
 * The function signatures mirror upstream src/utils/os.h (which is
 * BSD-licensed upstream) closely enough for wpa_ctrl.c to compile
 * unmodified; the implementations live in network/src/hostap-os.c and
 * are thin wrappers over libc/POSIX. Only the functions wpa_ctrl.c
 * actually calls are declared here.
 */
#ifndef URADOS_HOSTAP_OS_H
#define URADOS_HOSTAP_OS_H

#include <stddef.h>

typedef long os_time_t;

struct os_reltime {
	long sec;
	long usec;
};

void *os_malloc(size_t size);
void *os_zalloc(size_t size);
void os_free(void *ptr);
char *os_strdup(const char *s);
size_t os_strlcpy(char *dest, const char *src, size_t siz);
size_t os_strlen(const char *s);
int os_strncmp(const char *a, const char *b, size_t n);
const char *os_strchr(const char *s, int c);
void *os_memcpy(void *dest, const void *src, size_t n);
void *os_memset(void *dest, int val, size_t n);
int os_memcmp(const void *a, const void *b, size_t n);
int os_snprintf(char *buf, size_t size, const char *fmt, ...);
int os_snprintf_error(size_t size, int res);
void os_sleep(os_time_t sec, os_time_t usec);
int os_get_reltime(struct os_reltime *t);
int os_reltime_before(const struct os_reltime *a, const struct os_reltime *b);
void os_reltime_sub(const struct os_reltime *a, const struct os_reltime *b,
		    struct os_reltime *res);
int os_reltime_expired(const struct os_reltime *now,
		       const struct os_reltime *ts, os_time_t timeout_sec);

#endif /* URADOS_HOSTAP_OS_H */
