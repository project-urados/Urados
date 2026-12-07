/*
 * config.c - parse /urados/etc/sys-fw-manager.conf.
 *
 * Format: one "path = DIRECTORY" line per search tree, highest priority first.
 * Blank lines and lines starting with '#' are ignored. A missing file selects
 * the default tree. Nothing is partially loaded: on error the config is freed
 * and the caller receives -1.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "sys_fw_manager.h"

void sfm_seterr(char *err, size_t errlen, const char *fmt, ...)
{
	va_list ap;

	if (!err || errlen == 0)
		return;
	va_start(ap, fmt);
	vsnprintf(err, errlen, fmt, ap);
	va_end(ap);
}

static char *xdup(const char *s)
{
	char *d = strdup(s);

	if (!d) {
		perror("sys-fw-manager");
		exit(1);
	}
	return d;
}

void config_free(struct sfm_config *cfg)
{
	for (size_t i = 0; i < cfg->npaths; i++)
		free(cfg->paths[i]);
	memset(cfg, 0, sizeof *cfg);
}

/* Strip leading and trailing whitespace in place; returns the trimmed start. */
static char *trim(char *s)
{
	char *end;

	while (isspace((unsigned char)*s))
		s++;
	end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1]))
		*--end = '\0';
	return s;
}

/*
 * Normalise p in place (drop trailing slashes) and reject paths that cannot
 * be used as a firmware tree. On failure msg says why.
 */
static int check_path(char *p, char *msg, size_t msglen)
{
	size_t n = strlen(p);

	while (n > 1 && p[n - 1] == '/')
		p[--n] = '\0';
	if (p[0] != '/') {
		sfm_seterr(msg, msglen, "path must be an absolute directory: %s", p);
		return -1;
	}
	if (n == 1) {
		sfm_seterr(msg, msglen, "the root directory cannot be a firmware path");
		return -1;
	}
	if (n > SFM_PATH_MAX) {
		sfm_seterr(msg, msglen, "path is longer than %d bytes", SFM_PATH_MAX);
		return -1;
	}
	for (size_t i = 0; i < n; i++) {
		if (iscntrl((unsigned char)p[i])) {
			sfm_seterr(msg, msglen, "path contains control characters");
			return -1;
		}
	}
	if (strstr(p, "/../") || strstr(p, "/./") ||
	    (n >= 3 && !strcmp(p + n - 3, "/..")) ||
	    (n >= 2 && !strcmp(p + n - 2, "/."))) {
		sfm_seterr(msg, msglen, "path must not contain . or .. components: %s", p);
		return -1;
	}
	return 0;
}

int config_load(const char *file, struct sfm_config *cfg, bool *from_file,
		char *err, size_t errlen)
{
	FILE *f;
	char *line = NULL;
	char msg[512];
	size_t cap = 0;
	unsigned lineno = 0;
	int rc = -1;

	memset(cfg, 0, sizeof *cfg);
	*from_file = false;

	f = fopen(file, "r");
	if (!f) {
		if (errno != ENOENT) {
			sfm_seterr(err, errlen, "cannot read %s: %s", file, strerror(errno));
			return -1;
		}
		cfg->paths[0] = xdup(SFM_DEFAULT_FW_PATH);
		cfg->npaths = 1;
		return 0;
	}

	while (getline(&line, &cap, f) != -1) {
		char *s, *eq, *val, *p;

		lineno++;
		s = trim(line);
		if (*s == '\0' || *s == '#')
			continue;
		eq = strchr(s, '=');
		if (!eq) {
			sfm_seterr(err, errlen, "%s:%u: expected 'path = DIRECTORY'",
				   file, lineno);
			goto out;
		}
		*eq = '\0';
		if (strcmp(trim(s), "path") != 0) {
			sfm_seterr(err, errlen, "%s:%u: unknown setting '%s'",
				   file, lineno, s);
			goto out;
		}
		val = trim(eq + 1);
		if (*val == '\0') {
			sfm_seterr(err, errlen, "%s:%u: path has no directory",
				   file, lineno);
			goto out;
		}
		if (cfg->npaths == SFM_MAX_PATHS) {
			sfm_seterr(err, errlen, "%s:%u: more than %d path entries",
				   file, lineno, SFM_MAX_PATHS);
			goto out;
		}
		p = xdup(val);
		if (check_path(p, msg, sizeof msg) != 0) {
			sfm_seterr(err, errlen, "%s:%u: %s", file, lineno, msg);
			free(p);
			goto out;
		}
		for (size_t i = 0; i < cfg->npaths; i++) {
			if (!strcmp(cfg->paths[i], p)) {
				sfm_seterr(err, errlen, "%s:%u: duplicate path %s",
					   file, lineno, p);
				free(p);
				goto out;
			}
		}
		cfg->paths[cfg->npaths++] = p;
	}
	if (ferror(f)) {
		sfm_seterr(err, errlen, "cannot read %s", file);
		goto out;
	}
	if (cfg->npaths == 0) {
		sfm_seterr(err, errlen, "%s: no path entries", file);
		goto out;
	}
	*from_file = true;
	rc = 0;

out:
	free(line);
	fclose(f);
	if (rc != 0)
		config_free(cfg);
	return rc;
}

int config_check_dirs(const struct sfm_config *cfg, char *err, size_t errlen)
{
	for (size_t i = 0; i < cfg->npaths; i++) {
		struct stat st;

		if (stat(cfg->paths[i], &st) != 0) {
			sfm_seterr(err, errlen, "firmware path %s: %s",
				   cfg->paths[i], strerror(errno));
			return -1;
		}
		if (!S_ISDIR(st.st_mode)) {
			sfm_seterr(err, errlen, "firmware path %s is not a directory",
				   cfg->paths[i]);
			return -1;
		}
	}
	return 0;
}
