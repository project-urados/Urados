/*
 * main.c - sys-fw-manager entry point.
 *
 *   sys-fw-manager [-c CONFIG] [-p PARAM] [-r RUNDIR] [-n]
 *
 * Run once at boot, after /data and /run are mounted and before device drivers
 * probe, so their request_firmware() calls search the configured trees. With
 * -n the configuration is validated and the search order printed; nothing is
 * changed.
 *
 * Exit status: 0 success, 1 runtime failure, 2 usage or configuration error.
 */
#define _GNU_SOURCE
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sys_fw_manager.h"

static void usage(FILE *out, const char *self)
{
	fprintf(out,
		"usage: %s [-c CONFIG] [-p PARAM] [-r RUNDIR] [-n]\n"
		"\n"
		"  -c CONFIG  configuration file (default %s)\n"
		"  -p PARAM   firmware_class path parameter (default %s)\n"
		"  -r RUNDIR  directory for merged search trees (default %s)\n"
		"  -n         check the configuration only; change nothing\n"
		"  -V         print the version\n"
		"  -h         print this help\n",
		self, SFM_DEFAULT_CONFIG, SFM_DEFAULT_PARAM, SFM_DEFAULT_RUN_DIR);
}

static void print_order(const struct sfm_config *cfg)
{
	printf("sys-fw-manager: configuration OK, %zu search tree%s "
	       "(highest priority first)\n",
	       cfg->npaths, cfg->npaths == 1 ? "" : "s");
	for (size_t i = 0; i < cfg->npaths; i++)
		printf("  %zu. %s\n", i + 1, cfg->paths[i]);
}

int main(int argc, char **argv)
{
	struct sfm_opts o = {
		.config_path = SFM_DEFAULT_CONFIG,
		.param_path = SFM_DEFAULT_PARAM,
		.run_dir = SFM_DEFAULT_RUN_DIR,
		.check_only = false,
	};
	struct sfm_config cfg;
	const char *search;
	char target[PATH_MAX] = "";
	char err[512] = "";
	bool from_file;
	const char *self = argv[0];
	int opt;

	while ((opt = getopt(argc, argv, "c:p:r:nVh")) != -1) {
		switch (opt) {
		case 'c':
			o.config_path = optarg;
			break;
		case 'p':
			o.param_path = optarg;
			break;
		case 'r':
			o.run_dir = optarg;
			break;
		case 'n':
			o.check_only = true;
			break;
		case 'V':
			printf("sys-fw-manager %s\n", SFM_VERSION);
			return 0;
		case 'h':
			usage(stdout, self);
			return 0;
		default:
			usage(stderr, self);
			return 2;
		}
	}
	if (optind != argc) {
		fprintf(stderr, "sys-fw-manager: unexpected argument '%s'\n", argv[optind]);
		usage(stderr, self);
		return 2;
	}

	if (config_load(o.config_path, &cfg, &from_file, err, sizeof err) != 0) {
		fprintf(stderr, "sys-fw-manager: %s\n", err);
		return 2;
	}
	if (!from_file)
		fprintf(stderr, "sys-fw-manager: %s not found; using %s\n",
			o.config_path, SFM_DEFAULT_FW_PATH);

	if (config_check_dirs(&cfg, err, sizeof err) != 0) {
		fprintf(stderr, "sys-fw-manager: %s\n", err);
		config_free(&cfg);
		return 1;
	}

	if (o.check_only) {
		print_order(&cfg);
		config_free(&cfg);
		return 0;
	}

	/* One tree is handed to the kernel as-is; several need a merged view. */
	if (cfg.npaths == 1) {
		search = cfg.paths[0];
	} else {
		if (farm_build(&cfg, o.run_dir, target, sizeof target, err, sizeof err) != 0) {
			fprintf(stderr, "sys-fw-manager: %s\n", err);
			config_free(&cfg);
			return 1;
		}
		search = target;
	}

	if (kernel_fw_path_set(o.param_path, search, err, sizeof err) != 0) {
		fprintf(stderr, "sys-fw-manager: %s\n", err);
		if (cfg.npaths > 1)
			farm_remove(target);
		config_free(&cfg);
		return 1;
	}

	/* The kernel now uses 'search'; older generations are no longer needed. */
	if (farm_prune(o.run_dir, cfg.npaths == 1 ? NULL : strrchr(target, '/') + 1,
		       err, sizeof err) != 0)
		fprintf(stderr, "sys-fw-manager: warning: %s\n", err);

	printf("sys-fw-manager: kernel firmware search path is %s\n", search);
	config_free(&cfg);
	return 0;
}
