/*
 * sys_fw_manager.h - shared definitions for sys-fw-manager.
 *
 * The kernel's firmware loader searches for firmware only when a driver calls
 * request_firmware(). sys-fw-manager does not read firmware itself. It points
 * the kernel at the configured tree(s) by writing firmware_class.path, which
 * the kernel then searches before its built-in directories.
 */
#ifndef SYS_FW_MANAGER_H
#define SYS_FW_MANAGER_H

#include <stdbool.h>
#include <stddef.h>

#define SFM_VERSION         "0.1.0"
#define SFM_DEFAULT_CONFIG  "/urados/etc/sys-fw-manager.conf"
#define SFM_DEFAULT_FW_PATH "/data/system/lib/firmware"
#define SFM_DEFAULT_PARAM   "/sys/module/firmware_class/parameters/path"
#define SFM_DEFAULT_RUN_DIR "/run/sys-fw-manager"
#define SFM_MAX_PATHS       16
#define SFM_PATH_MAX        255   /* firmware_class.path is char[256] with NUL */
#define SFM_MAX_DEPTH       32    /* directory nesting limit when merging */

/* Search trees in priority order: paths[0] is searched first. */
struct sfm_config {
	char *paths[SFM_MAX_PATHS];
	size_t npaths;
};

struct sfm_opts {
	const char *config_path;
	const char *param_path;
	const char *run_dir;
	bool check_only;
};

/* Formats an error message into err; never overflows errlen. */
void sfm_seterr(char *err, size_t errlen, const char *fmt, ...);

/* config.c */
int config_load(const char *file, struct sfm_config *cfg, bool *from_file,
		char *err, size_t errlen);
void config_free(struct sfm_config *cfg);
int config_check_dirs(const struct sfm_config *cfg, char *err, size_t errlen);

/* farm.c: merge several trees into one directory the kernel can search. */
int farm_build(const struct sfm_config *cfg, const char *run_dir,
	       char *out, size_t outlen, char *err, size_t errlen);
int farm_prune(const char *run_dir, const char *keep, char *err, size_t errlen);
int farm_remove(const char *path);

/* kernel.c: write and verify firmware_class.path. */
int kernel_fw_path_set(const char *param, const char *value,
		       char *err, size_t errlen);

#endif /* SYS_FW_MANAGER_H */
