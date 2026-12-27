/*
 * fs.c - path and file helpers. Writes are made atomic with rename(2) so a
 * reader never observes a partially written configuration file.
 */
#include "uinit-net.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int unet_join_path(char *dst, size_t size, const char *root, const char *rel)
{
	int n;

	if (!root || !*root || !strcmp(root, "/")) {
		n = snprintf(dst, size, "/%s", rel);
	} else {
		size_t len = strlen(root);

		while (len > 1 && root[len - 1] == '/')
			len--;
		n = snprintf(dst, size, "%.*s/%s", (int)len, root, rel);
	}
	if (n < 0 || (size_t)n >= size)
		return -ENAMETOOLONG;
	return 0;
}

int unet_mkdirs(const char *path, mode_t mode)
{
	char buf[UNET_PATH_MAX];
	char *p;

	if (strlen(path) >= sizeof(buf))
		return -ENAMETOOLONG;
	strcpy(buf, path);

	for (p = buf + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(buf, mode) < 0 && errno != EEXIST)
			return -errno;
		*p = '/';
	}
	if (mkdir(buf, mode) < 0 && errno != EEXIST)
		return -errno;
	return 0;
}

int unet_write_file_atomic(const char *path, const char *data, size_t len,
			   mode_t mode)
{
	char tmp[UNET_PATH_MAX];
	size_t off = 0;
	int fd, r = 0;

	if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
		return -ENAMETOOLONG;

	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
	if (fd < 0)
		return -errno;

	while (off < len) {
		ssize_t w = write(fd, data + off, len - off);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			r = -errno;
			break;
		}
		off += (size_t)w;
	}
	if (r == 0 && (fchmod(fd, mode) < 0 || fsync(fd) < 0))
		r = -errno;
	if (close(fd) < 0 && r == 0)
		r = -errno;
	if (r == 0 && rename(tmp, path) < 0)
		r = -errno;
	if (r != 0)
		unlink(tmp);
	return r;
}

int unet_remove_file(const char *path)
{
	if (unlink(path) < 0 && errno != ENOENT)
		return -errno;
	return 0;
}

int unet_read_file(const char *path, char *buf, size_t size, size_t *len)
{
	size_t total = 0;
	int fd;

	if (size == 0)
		return -EINVAL;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;

	for (;;) {
		ssize_t r;

		if (total == size - 1) {
			/* Buffer full: accept only if the file ends exactly here. */
			char probe;

			r = read(fd, &probe, 1);
			close(fd);
			if (r < 0)
				return -errno;
			if (r > 0)
				return -EFBIG;
			buf[total] = '\0';
			if (len)
				*len = total;
			return 0;
		}
		r = read(fd, buf + total, size - 1 - total);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return -errno;
		}
		if (r == 0)
			break;
		total += (size_t)r;
	}
	close(fd);
	buf[total] = '\0';
	if (len)
		*len = total;
	return 0;
}
