/*
 * farm.c - merge several firmware trees into one directory for the kernel.
 *
 * The kernel accepts only one custom search path. With several configured
 * trees, a generation directory is built from symbolic links: every regular
 * file is linked to its source, the first tree in priority order wins for each
 * name, and directories are merged. The kernel reads through the links, so
 * edits to the source files are visible without rebuilding. Symbolic links to
 * directories are not followed.
 *
 * Generations are named gen-* under the run directory. The caller switches the
 * kernel to the new generation first, then calls farm_prune() to remove older
 * ones, so the kernel never sees a partly built tree.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <ftw.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "sys_fw_manager.h"

#define GEN_PREFIX "gen-"

struct farm_stats {
	size_t linked;
	size_t shadowed;
	size_t skipped;
};

static int join_path(char *out, size_t outlen, const char *dir, const char *name)
{
	int n = snprintf(out, outlen, "%s/%s", dir, name);

	return (n < 0 || (size_t)n >= outlen) ? -1 : 0;
}

static void skip_warn(const char *path, const char *why)
{
	fprintf(stderr, "sys-fw-manager: warning: skipping %s: %s\n", path, why);
}

/* Link every file under src into dst, recursing into directories. */
static int walk(const char *src, const char *dst, unsigned depth,
		struct farm_stats *st, char *err, size_t errlen)
{
	DIR *d = opendir(src);
	struct dirent *de;
	int rc = 0;

	if (!d) {
		skip_warn(src, strerror(errno));
		st->skipped++;
		return 0;
	}
	while ((de = readdir(d)) != NULL) {
		char s[PATH_MAX], t[PATH_MAX];
		struct stat sb, dst_sb;
		bool is_dir;

		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;
		if (join_path(s, sizeof s, src, de->d_name) != 0 ||
		    join_path(t, sizeof t, dst, de->d_name) != 0) {
			skip_warn(src, "path too long");
			st->skipped++;
			continue;
		}
		if (lstat(s, &sb) != 0) {
			skip_warn(s, strerror(errno));
			st->skipped++;
			continue;
		}

		if (S_ISLNK(sb.st_mode)) {
			if (stat(s, &sb) != 0) {
				skip_warn(s, "dangling symbolic link");
				st->skipped++;
				continue;
			}
			if (S_ISDIR(sb.st_mode)) {
				skip_warn(s, "symbolic link to a directory is not followed");
				st->skipped++;
				continue;
			}
			is_dir = false;
		} else if (S_ISDIR(sb.st_mode)) {
			is_dir = true;
		} else if (S_ISREG(sb.st_mode)) {
			is_dir = false;
		} else {
			continue;   /* devices, FIFOs, sockets: not firmware */
		}

		if (is_dir) {
			if (depth + 1 >= SFM_MAX_DEPTH) {
				skip_warn(s, "directory nesting too deep");
				st->skipped++;
				continue;
			}
			if (lstat(t, &dst_sb) == 0) {
				if (!S_ISDIR(dst_sb.st_mode)) {
					st->shadowed++;   /* a higher-priority file has this name */
					continue;
				}
			} else if (errno == ENOENT) {
				if (mkdir(t, 0755) != 0) {
					sfm_seterr(err, errlen, "cannot create %s: %s",
						   t, strerror(errno));
					rc = -1;
					break;
				}
			} else {
				sfm_seterr(err, errlen, "cannot inspect %s: %s",
					   t, strerror(errno));
				rc = -1;
				break;
			}
			if (walk(s, t, depth + 1, st, err, errlen) != 0) {
				rc = -1;
				break;
			}
		} else {
			if (lstat(t, &dst_sb) == 0) {
				st->shadowed++;   /* higher-priority tree already has it */
				continue;
			}
			if (errno != ENOENT) {
				sfm_seterr(err, errlen, "cannot inspect %s: %s",
					   t, strerror(errno));
				rc = -1;
				break;
			}
			if (symlink(s, t) != 0) {
				sfm_seterr(err, errlen, "cannot link %s: %s",
					   t, strerror(errno));
				rc = -1;
				break;
			}
			st->linked++;
		}
	}
	closedir(d);
	return rc;
}

static int remove_cb(const char *path, const struct stat *sb, int type,
		     struct FTW *ftw)
{
	(void)sb;
	(void)type;
	(void)ftw;
	return remove(path);
}

/* Remove a directory tree. Symbolic links are removed, never followed. */
int farm_remove(const char *path)
{
	return nftw(path, remove_cb, 16, FTW_DEPTH | FTW_PHYS);
}

int farm_build(const struct sfm_config *cfg, const char *run_dir,
	       char *out, size_t outlen, char *err, size_t errlen)
{
	struct farm_stats st = { 0, 0, 0 };
	char gen[PATH_MAX];
	bool made = false;

	if (mkdir(run_dir, 0755) != 0 && errno != EEXIST) {
		sfm_seterr(err, errlen, "cannot create run directory %s: %s",
			   run_dir, strerror(errno));
		return -1;
	}

	for (unsigned attempt = 0; attempt < 100 && !made; attempt++) {
		char name[128];

		snprintf(name, sizeof name, GEN_PREFIX "%ld-%ld-%u",
			 (long)getpid(), (long)time(NULL), attempt);
		if (join_path(gen, sizeof gen, run_dir, name) != 0) {
			sfm_seterr(err, errlen, "run directory path is too long");
			return -1;
		}
		if (mkdir(gen, 0755) == 0)
			made = true;
		else if (errno != EEXIST) {
			sfm_seterr(err, errlen, "cannot create %s: %s", gen, strerror(errno));
			return -1;
		}
	}
	if (!made) {
		sfm_seterr(err, errlen, "cannot create a generation directory in %s",
			   run_dir);
		return -1;
	}

	for (size_t i = 0; i < cfg->npaths; i++) {
		if (walk(cfg->paths[i], gen, 0, &st, err, errlen) != 0) {
			farm_remove(gen);
			return -1;
		}
	}

	if (strlen(gen) >= outlen) {
		sfm_seterr(err, errlen, "generation path is too long");
		farm_remove(gen);
		return -1;
	}
	snprintf(out, outlen, "%s", gen);
	printf("sys-fw-manager: merged %zu trees: %zu files linked, %zu shadowed, %zu skipped\n",
	       cfg->npaths, st.linked, st.shadowed, st.skipped);
	return 0;
}

/*
 * Remove every gen-* directory in run_dir except keep (a basename, or NULL to
 * remove all). A missing run directory is not an error.
 */
int farm_prune(const char *run_dir, const char *keep, char *err, size_t errlen)
{
	DIR *d = opendir(run_dir);
	struct dirent *de;
	int rc = 0;

	if (!d) {
		if (errno == ENOENT)
			return 0;
		sfm_seterr(err, errlen, "cannot read %s: %s", run_dir, strerror(errno));
		return -1;
	}
	while ((de = readdir(d)) != NULL) {
		char p[PATH_MAX];
		struct stat sb;

		if (strncmp(de->d_name, GEN_PREFIX, sizeof GEN_PREFIX - 1) != 0)
			continue;
		if (keep && !strcmp(de->d_name, keep))
			continue;
		if (join_path(p, sizeof p, run_dir, de->d_name) != 0)
			continue;
		if (lstat(p, &sb) != 0 || !S_ISDIR(sb.st_mode))
			continue;
		if (farm_remove(p) != 0) {
			sfm_seterr(err, errlen, "cannot remove old generation %s: %s",
				   p, strerror(errno));
			rc = -1;
		}
	}
	closedir(d);
	return rc;
}
