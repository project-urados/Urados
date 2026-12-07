/*
 * kernel.c - set the kernel firmware loader's custom search path.
 *
 * firmware_class exposes its search path as a module parameter. Writing it
 * replaces the path for every later request_firmware() call. The kernel still
 * searches its built-in directories (/lib/firmware/...) after the custom path.
 *
 * The sysfs file has no truncate semantics, so the value is written exactly
 * (no trailing newline) and read back to confirm the kernel accepted it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "sys_fw_manager.h"

int kernel_fw_path_set(const char *param, const char *value,
		       char *err, size_t errlen)
{
	char got[SFM_PATH_MAX + 2];
	size_t len = strlen(value);
	ssize_t n;
	int fd;

	if (len > SFM_PATH_MAX) {
		sfm_seterr(err, errlen, "path is longer than %d bytes", SFM_PATH_MAX);
		return -1;
	}

	fd = open(param, O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		sfm_seterr(err, errlen, "cannot open %s: %s", param, strerror(errno));
		return -1;
	}
	n = write(fd, value, len);
	if (n != (ssize_t)len) {
		sfm_seterr(err, errlen, "cannot set %s: %s", param,
			   n < 0 ? strerror(errno) : "short write");
		close(fd);
		return -1;
	}
	if (close(fd) != 0) {
		sfm_seterr(err, errlen, "cannot set %s: %s", param, strerror(errno));
		return -1;
	}

	fd = open(param, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		sfm_seterr(err, errlen, "cannot read back %s: %s", param, strerror(errno));
		return -1;
	}
	n = read(fd, got, sizeof got - 1);
	close(fd);
	if (n < 0) {
		sfm_seterr(err, errlen, "cannot read back %s: %s", param, strerror(errno));
		return -1;
	}
	got[n] = '\0';
	if (n > 0 && got[n - 1] == '\n')   /* sysfs show adds one newline */
		got[--n] = '\0';
	if (strcmp(got, value) != 0) {
		sfm_seterr(err, errlen, "%s reads back '%s', expected '%s'",
			   param, got, value);
		return -1;
	}
	return 0;
}
