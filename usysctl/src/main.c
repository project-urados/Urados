/*
 * main.c - usysctl entry point.
 *
 *   usysctl daemon [-f]          run the daemon (started automatically when needed)
 *   usysctl COMMAND [ARGS]       send a request to the daemon
 *
 * Global options (before COMMAND): -c CONFIG, -s SOCKET.
 */
#define _GNU_SOURCE
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "usysctl.h"

static void usage(FILE *out, const char *self)
{
	fprintf(out,
		"usage: %s [-c CONFIG] [-s SOCKET] COMMAND [ARGS]\n"
		"\n"
		"commands:\n"
		"  status [SERVICE]          show services, state, PID, enabled flag and flags\n"
		"  start SERVICE             start a service now\n"
		"  stop SERVICE              stop a service now\n"
		"  restart SERVICE           restart a service\n"
		"  enable SERVICE            start now and keep it running at boot (respawn)\n"
		"  disable SERVICE           stop now and do not start or respawn it\n"
		"  flag SERVICE FLAG on|off  switch a flag; a running service is restarted\n"
		"  reload                    re-read the configuration file\n"
		"  ping                      check that the daemon is answering\n"
		"  shutdown                  stop all services and the daemon\n"
		"  daemon [-f]               run the daemon (-f keeps it in the foreground)\n"
		"  version                   print the version\n"
		"\n"
		"defaults: config %s, socket %s\n",
		self, USYSCTL_DEFAULT_CONFIG, USYSCTL_DEFAULT_SOCKET);
}

int main(int argc, char **argv)
{
	struct usysctl_opts o = {
		.socket_path = USYSCTL_DEFAULT_SOCKET,
		.config_path = USYSCTL_DEFAULT_CONFIG,
	};
	const char *self = argv[0];
	int opt;

	/* Global options are only read before the command word. */
	while ((opt = getopt(argc, argv, "+c:s:h")) != -1) {
		switch (opt) {
		case 'c':
			o.config_path = optarg;
			break;
		case 's':
			o.socket_path = optarg;
			break;
		case 'h':
			usage(stdout, self);
			return 0;
		default:
			usage(stderr, self);
			return 2;
		}
	}
	if (optind >= argc) {
		usage(stderr, self);
		return 2;
	}

	{
		const char *cmd = argv[optind];

		if (!strcmp(cmd, "version")) {
			printf("usysctl %s\n", USYSCTL_VERSION);
			return 0;
		}
		if (!strcmp(cmd, "daemon")) {
			int dopt;

			optind++;
			while ((dopt = getopt(argc, argv, "+c:s:f")) != -1) {
				switch (dopt) {
				case 'c':
					o.config_path = optarg;
					break;
				case 's':
					o.socket_path = optarg;
					break;
				case 'f':
					o.foreground = true;
					break;
				default:
					usage(stderr, self);
					return 2;
				}
			}
			if (optind != argc) {
				fprintf(stderr, "usysctl: daemon takes no arguments\n");
				return 2;
			}
			return daemon_run(&o);
		}
		return client_run(&o, self, cmd, &argv[optind + 1], (size_t)(argc - optind - 1));
	}
}
