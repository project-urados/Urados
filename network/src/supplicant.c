/*
 * supplicant.c - wpa_supplicant child-process and control-client backend
 * for uinit-wirelessd.
 *
 * Architecture: wirelessd does not implement 802.11 association, the
 * 4-way handshake, or EAP. It spawns the system wpa_supplicant as a
 * child process (separate binary, separate package, BSD-3-Clause
 * upstream) and talks to it over the supplicant's Unix control socket
 * using the vendored BSD-3-Clause client in
 * network/vendor/hostap/src/common/wpa_ctrl.c. Two connections are
 * kept: one for commands (STATUS/SCAN/REASSOCIATE) and one ATTACHed
 * monitor connection for unsolicited CTRL-EVENT-* messages, exactly as
 * the wpa_ctrl API recommends.
 *
 * No wpa_supplicant, hostapd, EAP, or TLS code is linked into Urados
 * binaries. The supplicant is configured by the generated
 * wpa_supplicant.conf (see wireless-conf.c) and supervised here: if it
 * exits, wirelessd logs and restarts it with backoff.
 *
 * Signal safety: wirelessd installs handlers without SA_RESTART (see
 * util.c), so poll()/select() below return EINTR on SIGTERM and the
 * daemon loop notices unet_stop_requested promptly.
 */
#include "uinit-wireless.h"

#include "wpa_ctrl.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define SUPP_CTRL_REPLY_MAX 8192
#define SUPP_CONNECT_TRIES  30		/* 100 ms apart = 3 s for the socket */

struct uw_supplicant {
	const struct uw_config *cfg;
	char ifname[IFNAMSIZ];
	char ctrl_path[UW_PATH_MAX];
	pid_t pid;			/* child wpa_supplicant, 0 if not running */
	struct wpa_ctrl *cmd;		/* command connection */
	struct wpa_ctrl *mon;		/* ATTACHed event monitor */
	int connected;			/* CTRL-EVENT-CONNECTED seen */
	int terminating;		/* CTRL-EVENT-TERMINATING seen */
};

static int find_wlan_ifname(const char *want, char *out, size_t size)
{
	/* Without libnl in the daemon (by design), interface discovery
	 * uses /sys/class/net: a wireless interface has a `wireless`
	 * or `phy80211` entry. This matches how the kernel exposes
	 * cfg80211 devices and needs no netlink library at all. */
	struct dirent *de;
	DIR *d;
	int found = -ENODEV;

	d = opendir("/sys/class/net");
	if (!d)
		return -errno;
	while ((de = readdir(d)) != NULL) {
		char path[512];
		struct stat st;
		const char *name = de->d_name;

		if (!strcmp(name, ".") || !strcmp(name, "..") ||
		    !strcmp(name, "lo"))
			continue;
		if (want && strcmp(want, "auto") != 0 &&
		    strcmp(name, want) != 0)
			continue;
		snprintf(path, sizeof(path), "/sys/class/net/%s/phy80211", name);
		if (stat(path, &st) < 0) {
			snprintf(path, sizeof(path),
				 "/sys/class/net/%s/wireless", name);
			if (stat(path, &st) < 0)
				continue;
		}
		if (strlen(name) >= size)
			continue;
		memcpy(out, name, strlen(name) + 1);
		found = 0;
		break;
	}
	closedir(d);
	return found;
}

static pid_t spawn_supplicant(struct uw_supplicant *sup, const char *conf_path,
			      const char *ctrl_dir)
{
	const char *prog = sup->cfg->supplicant[0] ? sup->cfg->supplicant
						   : "wpa_supplicant";
	pid_t pid = fork();

	if (pid < 0)
		return -errno;
	if (pid == 0) {
		/* Child: wpa_supplicant -i <if> -c <conf> -C <ctrl_dir> -D nl80211
		 * Logging goes to the daemon's stderr via -t? No: wpa_supplicant
		 * logs to syslog by default with -s? Keep stdout/stderr
		 * inherited so Uinit captures supplicant output too. */
		execlp(prog, prog, "-i", sup->ifname, "-c", conf_path, "-C",
		       ctrl_dir, "-D", "nl80211", (char *)NULL);
		/* execlp only returns on failure. */
		_exit(127);
	}
	return pid;
}

static int ctrl_request(struct wpa_ctrl *ctrl, const char *cmd, char *reply,
			size_t reply_size)
{
	size_t len = reply_size - 1;
	int r;

	if (!ctrl)
		return -ENOTCONN;
	r = wpa_ctrl_request(ctrl, cmd, strlen(cmd), reply, &len, NULL);
	if (r < 0)
		return r == -2 ? -ETIMEDOUT : -EIO;
	reply[len] = '\0';
	return 0;
}

static int status_is_connected(const char *reply)
{
	return strstr(reply, "wpa_state=COMPLETED") != NULL;
}

static void parse_status(const char *reply, struct uw_state *out)
{
	char line[256];
	const char *p = reply;

	while (*p) {
		const char *eol = strchr(p, '\n');
		size_t len = eol ? (size_t)(eol - p) : strlen(p);

		if (len >= sizeof(line))
			len = sizeof(line) - 1;
		memcpy(line, p, len);
		line[len] = '\0';
		if (!strncmp(line, "ssid=", 5)) {
			size_t sl = strlen(line + 5);

			if (sl >= sizeof(out->ssid))
				sl = sizeof(out->ssid) - 1;
			memcpy(out->ssid, line + 5, sl);
			out->ssid[sl] = '\0';
		}
		else if (!strncmp(line, "bssid=", 6))
			out->has_bssid =
				uw_parse_bssid(line + 6, out->bssid) == 0;
		else if (!strncmp(line, "frequency=", 10))
			out->frequency = atoi(line + 10);
		if (!eol)
			break;
		p = eol + 1;
	}
}

int uw_supplicant_start(const struct uw_config *cfg, const char *root,
			const char *conf_path, const char *ctrl_dir,
			struct uw_supplicant **out)
{
	struct uw_supplicant *sup;
	char reply[SUPP_CTRL_REPLY_MAX];
	int r, tries;

	(void)root;
	sup = calloc(1, sizeof(*sup));
	if (!sup)
		return -ENOMEM;
	sup->cfg = cfg;

	/* An explicit interface name is trusted as-is: the operator (or
	 * netd.conf) named it, and a supplicant that cannot drive it
	 * fails to start, which the startup wait below detects and the
	 * daemon retries with backoff. Only "auto" needs discovery via
	 * /sys/class/net (no libnl in the daemon, by design). */
	if (cfg->ifname[0] && strcmp(cfg->ifname, "auto") != 0) {
		snprintf(sup->ifname, sizeof(sup->ifname), "%s", cfg->ifname);
		r = 0;
	} else {
		r = find_wlan_ifname(cfg->ifname, sup->ifname, sizeof(sup->ifname));
	}
	if (r < 0) {
		unet_log("no wireless interface found (wanted %s)", cfg->ifname);
		free(sup);
		return r;
	}
	snprintf(sup->ctrl_path, sizeof(sup->ctrl_path), "%s/%s", ctrl_dir,
		 sup->ifname);

	unet_mkdirs(ctrl_dir, 0755);
	sup->pid = spawn_supplicant(sup, conf_path, ctrl_dir);
	if (sup->pid < 0) {
		pid_t failed = sup->pid;

		free(sup);
		return (int)failed;
	}
	unet_log("started wpa_supplicant[%d] on %s", (int)sup->pid, sup->ifname);

	/* Wait (briefly) for the control socket, then connect. The
	 * supplicant creates the socket during initialisation; on a
	 * slow device this can take a moment. */
	for (tries = 0; tries < SUPP_CONNECT_TRIES; tries++) {
		struct stat st;
		pid_t w = waitpid(sup->pid, NULL, WNOHANG);

		if (w == sup->pid) {
			unet_log("wpa_supplicant exited during startup");
			sup->pid = 0;
			free(sup);
			return -EIO;
		}
		if (stat(sup->ctrl_path, &st) == 0)
			break;
		unet_sleep_ms(100);
		if (unet_stop_requested)
			break;
	}

	sup->cmd = wpa_ctrl_open(sup->ctrl_path);
	if (!sup->cmd) {
		unet_log("cannot open control socket %s", sup->ctrl_path);
		uw_supplicant_stop(sup);
		return -ENOENT;
	}
	sup->mon = wpa_ctrl_open(sup->ctrl_path);
	if (sup->mon && wpa_ctrl_attach(sup->mon) == 0) {
		/* Event monitor active. */
	} else {
		unet_log("warning: cannot attach event monitor");
		if (sup->mon) {
			wpa_ctrl_close(sup->mon);
			sup->mon = NULL;
		}
	}

	/* Initial STATUS syncs the connected flag after a restart. */
	reply[0] = '\0';
	if (ctrl_request(sup->cmd, "STATUS", reply, sizeof(reply)) == 0)
		sup->connected = status_is_connected(reply);

	*out = sup;
	return 0;
}

void uw_supplicant_stop(struct uw_supplicant *sup)
{
	if (!sup)
		return;
	if (sup->mon) {
		wpa_ctrl_detach(sup->mon);
		wpa_ctrl_close(sup->mon);
	}
	if (sup->cmd)
		wpa_ctrl_close(sup->cmd);
	if (sup->pid > 0) {
		int status;

		kill(sup->pid, SIGTERM);
		/* Give it a moment, then SIGKILL. wirelessd is shutting
		 * down (or restarting the supplicant); a wedged supplicant
		 * must not block shutdown forever. */
		for (int i = 0; i < 30; i++) {
			if (waitpid(sup->pid, &status, WNOHANG) == sup->pid)
				break;
			unet_sleep_ms(100);
		}
		if (waitpid(sup->pid, &status, WNOHANG) == 0) {
			kill(sup->pid, SIGKILL);
			waitpid(sup->pid, &status, 0);
		}
		sup->pid = 0;
	}
	free(sup);
}

int uw_supplicant_connected(const struct uw_supplicant *sup)
{
	return sup && sup->connected;
}

int uw_supplicant_poll_events(struct uw_supplicant *sup, int timeout_ms)
{
	char buf[SUPP_CTRL_REPLY_MAX];
	size_t len;
	int consumed = 0;

	if (!sup || !sup->mon)
		return 0;
	{
		struct pollfd pfd;
		int fd = wpa_ctrl_get_fd(sup->mon);
		int r;

		if (fd < 0)
			return 0;
		pfd.fd = fd;
		pfd.events = POLLIN;
		r = poll(&pfd, 1, timeout_ms);
		if (r <= 0)
			return 0;
	}
	while (wpa_ctrl_pending(sup->mon) > 0) {
		len = sizeof(buf) - 1;
		if (wpa_ctrl_recv(sup->mon, buf, &len) < 0)
			break;
		buf[len] = '\0';
		consumed = 1;
		if (!strncmp(buf, WPA_EVENT_CONNECTED,
			     strlen(WPA_EVENT_CONNECTED))) {
			sup->connected = 1;
			unet_log("associated (%s)", sup->ifname);
		} else if (!strncmp(buf, WPA_EVENT_DISCONNECTED,
				    strlen(WPA_EVENT_DISCONNECTED))) {
			sup->connected = 0;
			unet_log("disassociated (%s)", sup->ifname);
		} else if (!strncmp(buf, WPA_EVENT_TERMINATING,
				    strlen(WPA_EVENT_TERMINATING))) {
			sup->terminating = 1;
			sup->connected = 0;
		} else if (!strncmp(buf, WPA_EVENT_ASSOC_REJECT,
				    strlen(WPA_EVENT_ASSOC_REJECT)) ||
			   !strncmp(buf, WPA_EVENT_AUTH_REJECT,
				    strlen(WPA_EVENT_AUTH_REJECT))) {
			sup->connected = 0;
			unet_log("association rejected (%s)", sup->ifname);
		}
		/* Other events (EAP, password changed, ...) are logged by
		 * wpa_supplicant itself; wirelessd only tracks link state. */
	}
	/* A lost monitor connection (supplicant restart) looks like a
	 * disconnect; the daemon loop handles restart via
	 * uw_supplicant_alive(). */
	if (sup->terminating)
		sup->connected = 0;
	return consumed;
}

int uw_supplicant_alive(struct uw_supplicant *sup)
{
	int status;
	pid_t w;

	if (!sup || sup->pid <= 0)
		return 0;
	w = waitpid(sup->pid, &status, WNOHANG);
	if (w == sup->pid) {
		if (WIFEXITED(status))
			unet_log("wpa_supplicant exited (status %d)",
				 WEXITSTATUS(status));
		else if (WIFSIGNALED(status))
			unet_log("wpa_supplicant killed by signal %d",
				 WTERMSIG(status));
		else
			unet_log("wpa_supplicant exited");
		sup->pid = 0;
		sup->connected = 0;
		sup->terminating = 1;
		return 0;
	}
	if (w < 0 && errno == ECHILD) {
		/* Already reaped elsewhere; treat as exited. */
		sup->pid = 0;
		sup->connected = 0;
		sup->terminating = 1;
		return 0;
	}
	return 1;
}

int uw_supplicant_scan(struct uw_supplicant *sup)
{
	char reply[256];

	if (!sup || !sup->cmd)
		return -ENOTCONN;
	return ctrl_request(sup->cmd, "SCAN", reply, sizeof(reply));
}

int uw_supplicant_reconnect(struct uw_supplicant *sup)
{
	char reply[256];
	int r;

	if (!sup || !sup->cmd)
		return -ENOTCONN;
	/* REASSOCIATE forces a fresh association attempt with the
	 * best network in the generated config (priority order). */
	r = ctrl_request(sup->cmd, "REASSOCIATE", reply, sizeof(reply));
	if (r == 0 && strncmp(reply, "OK", 2) == 0)
		return 0;
	/* Fall back to SELECT_NETWORK on the first enabled network. */
	r = ctrl_request(sup->cmd, "SELECT_NETWORK 0", reply, sizeof(reply));
	return r;
}

int uw_supplicant_status(struct uw_supplicant *sup, struct uw_state *out)
{
	char reply[SUPP_CTRL_REPLY_MAX];
	int r;

	if (!sup || !sup->cmd)
		return -ENOTCONN;
	memset(out, 0, sizeof(*out));
	snprintf(out->ifname, sizeof(out->ifname), "%s", sup->ifname);
	r = ctrl_request(sup->cmd, "STATUS", reply, sizeof(reply));
	if (r < 0)
		return r;
	parse_status(reply, out);
	out->connected = sup->connected || status_is_connected(reply);
	out->updated_ms = unet_mono_ms();
	/* STATUS carries no RSSI; SIGNAL_POLL does on nl80211. */
	out->signal_dbm = uw_supplicant_signal_dbm(sup);
	return 0;
}

int uw_supplicant_signal_dbm(struct uw_supplicant *sup)
{
	char reply[SUPP_CTRL_REPLY_MAX];
	const char *p;
	int r;

	if (!sup || !sup->cmd)
		return -1;
	r = ctrl_request(sup->cmd, "SIGNAL_POLL", reply, sizeof(reply));
	if (r < 0)
		return -1;
	p = strstr(reply, "RSSI=");
	if (!p)
		return -1;
	return atoi(p + 5);
}
