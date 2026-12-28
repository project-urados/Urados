/*
 * hostap-embedded.c - Urados lifecycle wrapper for the hostap station engine.
 * Copyright (c) 2026 Urados contributors.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The hostap implementation called here is separately licensed under the
 * BSD terms reproduced in network/vendor/hostap/COPYING.
 */
#include "includes.h"
#include "common.h"
#include "crypto/crypto.h"
#include "eloop.h"
#include "wpa_supplicant_i.h"

#include <errno.h>
#include <unistd.h>

static void stop_from_pipe(int fd, void *eloop_ctx, void *sock_ctx)
{
	char byte;
	ssize_t n;

	(void)eloop_ctx;
	(void)sock_ctx;
	do {
		n = read(fd, &byte, sizeof(byte));
	} while (n < 0 && errno == EINTR);
	(void)n;
	eloop_terminate();
}

int uw_hostap_embedded_run(const char *ifname, const char *confname,
			   int stop_fd)
{
	struct wpa_params params;
	struct wpa_interface iface;
	struct wpa_global *global = NULL;
	int ret = -EIO;
	int os_initialized = 0;

	if (os_program_init() != 0)
		return -EIO;
	os_initialized = 1;
	memset(&params, 0, sizeof(params));
	memset(&iface, 0, sizeof(iface));
	params.wpa_debug_level = MSG_INFO;

	global = wpa_supplicant_init(&params);
	if (!global)
		goto out;
	iface.ifname = ifname;
	iface.confname = confname;
	iface.driver = "nl80211";
	if (!wpa_supplicant_add_iface(global, &iface, NULL))
		goto out;
	if (eloop_register_read_sock(stop_fd, stop_from_pipe, NULL, NULL) < 0)
		goto out;

	/* Do not call wpa_supplicant_run(): it installs process-wide signal
	 * handlers. The daemon owns signals and wakes this private eloop through
	 * the pipe registered above. */
	eloop_run();
	eloop_unregister_read_sock(stop_fd);
	ret = 0;

out:
	if (global)
		wpa_supplicant_deinit(global);
	crypto_unload();
	if (os_initialized)
		os_program_deinit();
	return ret;
}
