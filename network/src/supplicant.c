/*
 * supplicant.c - in-process hostap WPA station backend for uinit-wirelessd.
 *
 * The BSD-licensed hostap/wpa_supplicant engine is compiled into this
 * executable from the pinned source subset in vendor/hostap/embedded. A
 * worker owns its eloop; the daemon retains signal ownership and interacts
 * through the engine's private Unix control socket using the BSD wpa_ctrl
 * client. No wpa_supplicant executable is launched.
 *
 * libnl and libcrypto are dynamically linked; see THIRD-PARTY-LICENSES.md.
 */
#include "uinit-wireless.h"

#include "wpa_ctrl.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SUPP_CTRL_REPLY_MAX 8192
#define SUPP_CONNECT_TRIES  50		/* 100 ms apart = 5 s for the socket */

struct uw_supplicant {
	char ifname[IFNAMSIZ];
	char conf_path[UW_PATH_MAX];
	char ctrl_path[UW_PATH_MAX];
	struct wpa_ctrl *cmd;		/* command connection */
	struct wpa_ctrl *mon;		/* ATTACHed event monitor */
	pthread_t thread;
	int thread_started;
	int stop_pipe[2];		/* daemon -> hostap eloop shutdown */
	atomic_int thread_done;
	int engine_result;
	int connected;			/* CTRL-EVENT-CONNECTED seen */
	int terminating;		/* worker exited */
};

extern int uw_hostap_embedded_run(const char *ifname, const char *confname,
				  int stop_fd);

static int find_wlan_ifname(const char *want, char *out, size_t size)
{
	/* Use the kernel's sysfs wireless markers to discover an interface;
	 * the embedded nl80211 driver handles association and scan operations. */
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
			snprintf(path, sizeof(path), "/sys/class/net/%s/wireless", name);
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

static void *engine_thread(void *arg)
{
	struct uw_supplicant *sup = arg;

	sup->engine_result = uw_hostap_embedded_run(sup->ifname, sup->conf_path,
						    sup->stop_pipe[0]);
	atomic_store_explicit(&sup->thread_done, 1, memory_order_release);
	return NULL;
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

static void close_pipe(struct uw_supplicant *sup)
{
	int i;

	for (i = 0; i < 2; i++) {
		if (sup->stop_pipe[i] >= 0) {
			close(sup->stop_pipe[i]);
			sup->stop_pipe[i] = -1;
		}
	}
}

static void join_engine(struct uw_supplicant *sup)
{
	if (!sup->thread_started)
		return;
	if (!atomic_load_explicit(&sup->thread_done, memory_order_acquire)) {
		char byte = 'x';
		ssize_t n;

		do {
			n = write(sup->stop_pipe[1], &byte, 1);
		} while (n < 0 && errno == EINTR);
	}
	pthread_join(sup->thread, NULL);
	sup->thread_started = 0;
	close_pipe(sup);
}

int uw_supplicant_start(const struct uw_config *cfg, const char *root,
			const char *conf_path, const char *ctrl_dir,
			struct uw_supplicant **out)
{
	struct uw_supplicant *sup;
	struct stat st;
	int r, tries, socket_ready = 0;

	(void)root;
	if (!cfg || !conf_path || !ctrl_dir || !out)
		return -EINVAL;
	*out = NULL;
	sup = calloc(1, sizeof(*sup));
	if (!sup)
		return -ENOMEM;
	sup->stop_pipe[0] = -1;
	sup->stop_pipe[1] = -1;
	atomic_init(&sup->thread_done, 0);

	/* Explicit interface names are trusted as configured. Only auto needs
	 * discovery through /sys/class/net; no separate network program runs. */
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
	if (snprintf(sup->ctrl_path, sizeof(sup->ctrl_path), "%s/%s", ctrl_dir,
		     sup->ifname) >= (int)sizeof(sup->ctrl_path) ||
	    snprintf(sup->conf_path, sizeof(sup->conf_path), "%s", conf_path) >=
		     (int)sizeof(sup->conf_path)) {
		free(sup);
		return -ENAMETOOLONG;
	}
	r = unet_mkdirs(ctrl_dir, 0700);
	if (r < 0) {
		free(sup);
		return r;
	}
	if (chmod(ctrl_dir, 0700) < 0) {
		r = -errno;
		free(sup);
		return r;
	}
	if (pipe(sup->stop_pipe) < 0) {
		r = -errno;
		free(sup);
		return r;
	}
	(void)fcntl(sup->stop_pipe[0], F_SETFD, FD_CLOEXEC);
	(void)fcntl(sup->stop_pipe[1], F_SETFD, FD_CLOEXEC);

	r = pthread_create(&sup->thread, NULL, engine_thread, sup);
	if (r != 0) {
		close_pipe(sup);
		free(sup);
		return -r;
	}
	sup->thread_started = 1;
	unet_log("started embedded hostap engine on %s", sup->ifname);

	/* The hostap worker initializes nl80211 and its private control socket.
	 * Abort promptly if initialization fails, or if the daemon is stopping. */
	for (tries = 0; tries < SUPP_CONNECT_TRIES; tries++) {
		if (atomic_load_explicit(&sup->thread_done, memory_order_acquire))
			break;
		if (lstat(sup->ctrl_path, &st) == 0 && S_ISSOCK(st.st_mode)) {
			socket_ready = 1;
			break;
		}
		if (unet_stop_requested)
			break;
		unet_sleep_ms(100);
	}
	if (!socket_ready) {
		int result = -EIO;

		if (atomic_load_explicit(&sup->thread_done, memory_order_acquire))
			unet_log("embedded hostap engine failed during startup (result %d)",
				 sup->engine_result);
		else
			result = unet_stop_requested ? -EINTR : -ETIMEDOUT;
		uw_supplicant_stop(sup);
		return result;
	}

	sup->cmd = wpa_ctrl_open(sup->ctrl_path);
	if (!sup->cmd) {
		unet_log("cannot open embedded control socket %s", sup->ctrl_path);
		uw_supplicant_stop(sup);
		return -ENOENT;
	}
	sup->mon = wpa_ctrl_open(sup->ctrl_path);
	if (sup->mon && wpa_ctrl_attach(sup->mon) == 0) {
		/* Monitor connection active. */
	} else {
		unet_log("warning: cannot attach embedded event monitor");
		if (sup->mon) {
			wpa_ctrl_close(sup->mon);
			sup->mon = NULL;
		}
	}

	/* Initial STATUS syncs the connected flag after a worker restart. */
	{
		char reply[SUPP_CTRL_REPLY_MAX] = "";

		if (ctrl_request(sup->cmd, "STATUS", reply, sizeof(reply)) == 0)
			sup->connected = status_is_connected(reply);
	}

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
	join_engine(sup);
	close_pipe(sup);
	free(sup);
}

int uw_supplicant_connected(const struct uw_supplicant *sup)
{
	return sup && sup->connected;
}

static const char *event_payload(char *buf)
{
	/* Monitor datagrams may begin with a syslog-style priority marker. */
	if (buf[0] == '<') {
		char *end = strchr(buf, '>');

		if (end)
			return end + 1;
	}
	return buf;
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
		const char *event;

		len = sizeof(buf) - 1;
		if (wpa_ctrl_recv(sup->mon, buf, &len) < 0)
			break;
		buf[len] = '\0';
		event = event_payload(buf);
		consumed = 1;
		if (!strncmp(event, WPA_EVENT_CONNECTED,
			     strlen(WPA_EVENT_CONNECTED))) {
			sup->connected = 1;
			unet_log("associated (%s)", sup->ifname);
		} else if (!strncmp(event, WPA_EVENT_DISCONNECTED,
				    strlen(WPA_EVENT_DISCONNECTED))) {
			sup->connected = 0;
			unet_log("disassociated (%s)", sup->ifname);
		} else if (!strncmp(event, WPA_EVENT_TERMINATING,
				    strlen(WPA_EVENT_TERMINATING))) {
			sup->terminating = 1;
			sup->connected = 0;
		} else if (!strncmp(event, WPA_EVENT_ASSOC_REJECT,
				    strlen(WPA_EVENT_ASSOC_REJECT)) ||
			   !strncmp(event, WPA_EVENT_AUTH_REJECT,
				    strlen(WPA_EVENT_AUTH_REJECT))) {
			sup->connected = 0;
			unet_log("association rejected (%s)", sup->ifname);
		}
	}
	if (sup->terminating)
		sup->connected = 0;
	return consumed;
}

int uw_supplicant_alive(struct uw_supplicant *sup)
{
	if (!sup || !sup->thread_started)
		return 0;
	if (atomic_load_explicit(&sup->thread_done, memory_order_acquire)) {
		if (!sup->terminating)
			unet_log("embedded hostap engine exited (result %d)",
				 sup->engine_result);
		sup->terminating = 1;
		sup->connected = 0;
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
	r = ctrl_request(sup->cmd, "REASSOCIATE", reply, sizeof(reply));
	if (r == 0 && strncmp(reply, "OK", 2) == 0)
		return 0;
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
	return p ? atoi(p + 5) : -1;
}
