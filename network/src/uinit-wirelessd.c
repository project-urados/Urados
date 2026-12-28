/*
 * uinit-wirelessd - Urados wireless association manager.
 *
 * Lifecycle, run in the foreground so Uinit can supervise it:
 *
 *   1. Read wirelessd.conf (optional; defaults to scan-only with no
 *      configured networks).
 *   2. Generate wpa_supplicant.conf (mode 0600) from the configured
 *      networks and start the system wpa_supplicant as a child process.
 *   3. Monitor the supplicant control interface for CTRL-EVENT-CONNECTED
 *      / DISCONNECTED. On association, publish wireless-state.conf
 *      (interface, SSID, BSSID, frequency, RSSI) below run/network/.
 *      uinit-netd does not read it today (see docs/WIRELESS.md for the
 *      handoff); it is the stable contract for netd integration and for
 *      operators.
 *   4. Optionally scan periodically while disconnected (scan_mode =
 *      periodic) so wpa_supplicant can roam to a configured network.
 *      On-demand scanning is done with `uinit-wlan-scan` or wpa_cli.
 *   5. If wpa_supplicant exits, restart it with exponential backoff.
 *   6. On SIGTERM/SIGINT, terminate the supplicant, remove the state
 *      file, and exit 0.
 *
 * License boundary: this daemon links only the vendored BSD-3-Clause
 * wpa_ctrl client (network/vendor/hostap/) and libc. It does not link
 * libnl (LGPL-2.1) or any wpa_supplicant code. The supplicant is an
 * external process speaking a documented Unix-socket protocol. See
 * docs/WIRELESS.md and network/THIRD-PARTY-LICENSES.md.
 */
#include "uinit-wireless.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WIRELESSD_VERSION      "0.1.0"
#define WIRELESSD_TICK_MS      250
#define WIRELESSD_BACKOFF_MIN_MS 1000
#define WIRELESSD_BACKOFF_MAX_MS 30000

struct wirelessd {
	struct uw_config cfg;
	int verbose;
	char root[UW_PATH_MAX];
	char run_dir[UW_PATH_MAX];
	char conf_path[UW_PATH_MAX];
	char ctrl_dir[UW_PATH_MAX];
	char state_path[UW_PATH_MAX];
	struct uw_supplicant *sup;
	int64_t next_scan_ms;
	int64_t next_restart_ms;
	int64_t connect_deadline_ms;	/* 0 = not associating */
	int backoff_ms;
	int was_connected;
};

static void usage(FILE *out)
{
	fprintf(out,
		"Usage: uinit-wirelessd [--root DIR] [--check] [-v] [--help] [--version]\n"
		"\n"
		"  --root DIR  read config and write state below DIR (staging/tests)\n"
		"  --check     validate wirelessd.conf and exit without touching the network\n"
		"  -v          trace association and supplicant handling\n");
}

static int load_config(struct wirelessd *d, char *err, size_t errlen)
{
	char path[UW_PATH_MAX];
	int r = unet_join_path(path, sizeof(path), d->root, UW_CONF_REL);

	if (r < 0)
		return r;
	return uw_config_load(path, &d->cfg, err, errlen);
}

static const char *keymgmt_name(enum uw_keymgmt k)
{
	switch (k) {
	case UW_KEYMGMT_OPEN:
		return "NONE";
	case UW_KEYMGMT_WEP:
		return "WEP";
	case UW_KEYMGMT_EAP:
		return "WPA-EAP";
	default:
		return "WPA-PSK";
	}
}

static void print_config(const struct uw_config *c)
{
	int i;

	printf("interface: %s\n", c->ifname);
	printf("supplicant: %s\n", c->supplicant[0] ? c->supplicant : "(PATH search)");
	printf("connect_timeout: %u\n", c->connect_timeout);
	printf("scan_mode: %s\n",
	       c->scan_mode == UW_SCAN_PERIODIC ? "periodic" : "on-demand");
	printf("scan_interval: %u\n", c->scan_interval);
	printf("autoreconnect: %s\n", c->autoreconnect ? "yes" : "no");
	printf("networks: %d\n", c->nnets);
	for (i = 0; i < c->nnets; i++) {
		const struct uw_network *n = &c->nets[i];
		char bssid[18];

		printf("network %d: ssid=%s keymgmt=%s", i, n->ssid,
		       keymgmt_name(n->keymgmt));
		if (n->bssid_set && uw_format_bssid(n->bssid, bssid, sizeof(bssid)) == 0)
			printf(" bssid=%s", bssid);
		if (n->priority)
			printf(" priority=%d", n->priority);
		if (n->disabled)
			printf(" disabled");
		printf("\n");
		/* Secrets are never printed by --check. */
	}
}

static int write_supplicant_conf(struct wirelessd *d)
{
	static char text[UW_CONF_MAX];
	char ctrl_abs[UW_PATH_MAX];
	size_t len;
	int r;

	if (unet_join_path(ctrl_abs, sizeof(ctrl_abs), d->root, UW_CTRL_DIR_REL) < 0)
		return -ENAMETOOLONG;
	r = uw_render_supplicant_conf(&d->cfg, text, sizeof(text), &len);
	if (r < 0)
		return r;
	/* The renderer emits the relative ctrl_interface for --check
	 * readability; the file wpa_supplicant actually reads needs the
	 * absolute path below --root. Rewrite that one line. */
	{
		char *p = strstr(text, "ctrl_interface=" UW_CTRL_DIR_REL "\n");
		char repl[UW_PATH_MAX + 32];
		size_t plen, rlen, tail;

		if (!p)
			return -EPROTO;
		plen = (size_t)(p - text);
		snprintf(repl, sizeof(repl), "ctrl_interface=%s\n", ctrl_abs);
		rlen = strlen(repl);
		tail = len - plen - strlen("ctrl_interface=" UW_CTRL_DIR_REL "\n");
		if (plen + rlen + tail >= sizeof(text))
			return -ENOSPC;
		memmove(text + plen + rlen,
			text + plen + strlen("ctrl_interface=" UW_CTRL_DIR_REL "\n"),
			tail);
		memcpy(text + plen, repl, rlen);
		len = plen + rlen + tail;
	}
	if (unet_mkdirs(d->run_dir, 0755) < 0)
		unet_log("warning: cannot create %s", d->run_dir);
	/* Mode 0600: the generated file carries PSKs and EAP passwords. */
	return unet_write_file_atomic(d->conf_path, text, len, 0600);
}

static void publish_state(struct wirelessd *d)
{
	struct uw_state st;
	static char text[UW_CONF_MAX];
	size_t len;
	int r;

	memset(&st, 0, sizeof(st));
	if (d->sup && uw_supplicant_status(d->sup, &st) == 0) {
		/* status() already filled ifname/updated_ms. */
	} else {
		snprintf(st.ifname, sizeof(st.ifname), "%s",
			 d->cfg.ifname);
		st.updated_ms = unet_mono_ms();
	}
	r = uw_render_state(&st, text, sizeof(text), &len);
	if (r == 0)
		unet_write_file_atomic(d->state_path, text, len, 0644);
	if (d->verbose)
		unet_log("state: connected=%s ssid=%s", st.connected ? "yes" : "no",
			 st.ssid[0] ? st.ssid : "(none)");
}

static void start_supplicant(struct wirelessd *d)
{
	int r;

	r = write_supplicant_conf(d);
	if (r < 0) {
		unet_log("cannot write %s: %s", d->conf_path, strerror(-r));
		return;
	}
	r = uw_supplicant_start(&d->cfg, d->root, d->conf_path, d->ctrl_dir,
				&d->sup);
	if (r < 0) {
		unet_log("cannot start wpa_supplicant: %s; will retry",
			 strerror(-r));
		d->sup = NULL;
		d->next_restart_ms = unet_mono_ms() + d->backoff_ms;
		if (d->backoff_ms < WIRELESSD_BACKOFF_MAX_MS)
			d->backoff_ms *= 2;
		return;
	}
	d->backoff_ms = WIRELESSD_BACKOFF_MIN_MS;
	d->next_scan_ms = 0;
	d->connect_deadline_ms = 0;
	publish_state(d);
}

static void stop_supplicant(struct wirelessd *d)
{
	if (d->sup) {
		uw_supplicant_stop(d->sup);
		d->sup = NULL;
	}
	d->was_connected = 0;
	d->connect_deadline_ms = 0;
}

/* Tear down a dead supplicant (already reaped by uw_supplicant_alive)
 * and schedule its restart with exponential backoff. */
static void handle_supplicant_exit(struct wirelessd *d)
{
	unet_log("wpa_supplicant gone; restarting in %d ms", d->backoff_ms);
	stop_supplicant(d);
	unet_remove_file(d->state_path);
	d->next_restart_ms = unet_mono_ms() + d->backoff_ms;
	if (d->backoff_ms < WIRELESSD_BACKOFF_MAX_MS)
		d->backoff_ms *= 2;
}

static void step(struct wirelessd *d)
{
	int64_t now = unet_mono_ms();
	int connected;

	if (!d->sup) {
		if (now >= d->next_restart_ms)
			start_supplicant(d);
		return;
	}

	if (!uw_supplicant_alive(d->sup)) {
		handle_supplicant_exit(d);
		return;
	}

	uw_supplicant_poll_events(d->sup, WIRELESSD_TICK_MS);
	connected = uw_supplicant_connected(d->sup);

	if (connected != d->was_connected) {
		d->was_connected = connected;
		publish_state(d);
		if (!connected && d->cfg.autoreconnect)
			uw_supplicant_reconnect(d->sup);
	}

	/* connect_timeout: while we expect an association (networks are
	 * configured and we are not connected), enforce the operator's
	 * deadline. On expiry, log and re-issue REASSOCIATE so a stuck
	 * association attempt gets a fresh start; the supplicant itself
	 * remains authoritative for each individual attempt. */
	if (d->cfg.nnets > 0 && !connected) {
		if (d->connect_deadline_ms == 0)
			d->connect_deadline_ms =
				now + (int64_t)d->cfg.connect_timeout * 1000;
		else if (now >= d->connect_deadline_ms) {
			unet_log("association did not complete within %u s; reassociating",
				 d->cfg.connect_timeout);
			if (d->cfg.autoreconnect)
				uw_supplicant_reconnect(d->sup);
			d->connect_deadline_ms =
				now + (int64_t)d->cfg.connect_timeout * 1000;
		}
	} else {
		d->connect_deadline_ms = 0;
	}

	if (!connected && d->cfg.scan_mode == UW_SCAN_PERIODIC &&
	    now >= d->next_scan_ms) {
		uw_supplicant_scan(d->sup);
		d->next_scan_ms = now + (int64_t)d->cfg.scan_interval * 1000;
	}

	/* Periodic state refresh keeps RSSI/frequency current while
	 * associated. The STATUS round-trip is cheap and local. */
	if (connected && now >= d->next_scan_ms) {
		publish_state(d);
		d->next_scan_ms = now + 5000;
	}
}

static int run(struct wirelessd *d)
{
	unet_install_signal_handlers();

	if (unet_mkdirs(d->run_dir, 0755) < 0)
		unet_log("warning: cannot create %s", d->run_dir);
	unet_remove_file(d->state_path);

	unet_log("started (interface=%s, networks=%d, scan=%s)",
		 d->cfg.ifname, d->cfg.nnets,
		 d->cfg.scan_mode == UW_SCAN_PERIODIC ? "periodic" : "on-demand");

	while (!unet_stop_requested) {
		step(d);
		unet_sleep_ms(50);
	}

	stop_supplicant(d);
	unet_remove_file(d->state_path);
	unet_log("stopped");
	return 0;
}

int main(int argc, char **argv)
{
	struct wirelessd d;
	char err[256] = "";
	int check = 0;
	int i, r;

	unet_prog = "uinit-wirelessd";
	memset(&d, 0, sizeof(d));
	snprintf(d.root, sizeof(d.root), "/");
	d.backoff_ms = WIRELESSD_BACKOFF_MIN_MS;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
			usage(stdout);
			return 0;
		}
		if (!strcmp(argv[i], "--version")) {
			puts("uinit-wirelessd " WIRELESSD_VERSION);
			return 0;
		}
		if (!strcmp(argv[i], "--check")) {
			check = 1;
		} else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose")) {
			d.verbose = 1;
		} else if (!strcmp(argv[i], "--root") && i + 1 < argc) {
			snprintf(d.root, sizeof(d.root), "%s", argv[++i]);
		} else {
			usage(stderr);
			return UW_EX_USAGE;
		}
	}

	if (unet_join_path(d.conf_path, sizeof(d.conf_path), d.root,
			   UW_SUPP_CONF_REL) < 0 ||
	    unet_join_path(d.ctrl_dir, sizeof(d.ctrl_dir), d.root,
			   UW_CTRL_DIR_REL) < 0 ||
	    unet_join_path(d.run_dir, sizeof(d.run_dir), d.root,
			   UW_RUN_DIR_REL) < 0 ||
	    unet_join_path(d.state_path, sizeof(d.state_path), d.root,
			   UW_STATE_REL) < 0) {
		unet_log("root path too long");
		return UW_EX_CONFIG;
	}

	r = load_config(&d, err, sizeof(err));
	if (r < 0) {
		unet_log("configuration error: %s", err[0] ? err : strerror(-r));
		return UW_EX_CONFIG;
	}

	if (check) {
		print_config(&d.cfg);
		return 0;
	}

	return run(&d);
}
