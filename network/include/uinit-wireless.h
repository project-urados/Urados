/*
 * uinit-wireless.h - declarations for Urados wireless support.
 *
 * Two programs share this header:
 *
 *   uinit-wirelessd - foreground daemon that owns wireless association.
 *   It drives an external wpa_supplicant process over the supplicant's
 *   Unix control socket, using the vendored BSD-3-Clause control client
 *   in network/vendor/hostap/ (wpa_ctrl.c). No wpa_supplicant code is
 *   linked into Urados binaries; the supplicant remains a separate
 *   process and a separate package. See docs/WIRELESS.md.
 *
 *   uinit-wlan-scan - optional helper that lists nearby networks via
 *   nl80211. It is the only Urados binary that links libnl (LGPL-2.1),
 *   and it always links it dynamically. It is a thin process boundary:
 *   wirelessd reads its stdout, never its library. See the "License
 *   boundary" section of docs/WIRELESS.md.
 *
 * License posture (enforced by network/Makefile):
 *
 *   - Urados code in this component is Apache-2.0, matching the rest of
 *     the repository. It may also be used under BSD terms; nothing here
 *     is GPL or LGPL.
 *   - The vendored wpa_ctrl client is BSD-3-Clause (Jouni Malinen /
 *     hostap contributors). Its license text is shipped in
 *     network/third_party/BSD-3-Clause.txt and must accompany binaries.
 *   - libnl is LGPL-2.1. It is never statically linked, never vendored,
 *     and never linked into uinit-wirelessd or uinit-netd. If a future
 *     need arises for an LGPL library in the daemon itself, it must be
 *     dynamically linked (-Wl,-Bdynamic) with the LGPL notices shipped.
 *
 * Build with -D_GNU_SOURCE (set by network/Makefile).
 */
#ifndef UINIT_WIRELESS_H
#define UINIT_WIRELESS_H

#include <linux/if.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* Paths relative to the root (see unet_join_path). wirelessd.conf lives
 * next to netd.conf; runtime state lives below run/network like netd. */
#define UW_CONF_REL         "data/system/etc/network/wirelessd.conf"
#define UW_RUN_DIR_REL      "run/network"
#define UW_STATE_REL        "run/network/wireless-state.conf"
#define UW_SUPP_CONF_REL    "run/network/wpa_supplicant.conf"
#define UW_CTRL_DIR_REL     "run/network/wpa_ctrl"
/* Control-socket directory passed to wpa_supplicant (-C). The supplicant
 * creates <dir>/<ifname> sockets there; wirelessd connects to them. */
#define UW_MAX_NETWORKS     8
#define UW_SSID_MAX         32
#define UW_PSK_MAX          63
#define UW_BSSID_LEN        6
#define UW_PATH_MAX         4096
#define UW_CONF_MAX         16384
#define UW_SCAN_MAX         64

/* sysexits-style status codes (same values as uinit-net.h). */
#define UW_EX_USAGE         64
#define UW_EX_CONFIG        78

enum uw_keymgmt {
	UW_KEYMGMT_PSK = 0,	/* WPA/WPA2/WPA3-Personal (SAE/CCMP) */
	UW_KEYMGMT_OPEN = 1,	/* no authentication (key_mgmt=NONE) */
	UW_KEYMGMT_WEP = 2,	/* legacy static WEP */
	UW_KEYMGMT_EAP = 3	/* WPA-Enterprise (802.1X/EAP) */
};

enum uw_scan_mode {
	UW_SCAN_ON_DEMAND = 0,	/* scan only via the scan helper / wpa_cli */
	UW_SCAN_PERIODIC = 1	/* also scan on an interval while disconnected */
};

/* One configured network (one `network { ... }` profile in the generated
 * wpa_supplicant.conf). ssid/psk are kept in memory only; the generated
 * supplicant config is written mode 0600 below the root. */
struct uw_network {
	char ssid[UW_SSID_MAX + 1];
	uint8_t bssid_set;
	uint8_t bssid[UW_BSSID_LEN];
	enum uw_keymgmt keymgmt;
	char psk[65];			/* passphrase (8..63) or 64-hex raw PSK */
	char wep_key0[27];		/* 5/13-char ASCII or 10/26 hex */
	uint8_t wep_tx_idx;		/* 0..3 */
	char identity[64];		/* EAP identity */
	char password[64];		/* EAP password */
	char phase1[128];		/* EAP phase1 params (peapver, tls_ca...) */
	char phase2[128];		/* EAP phase2 params (auth=MSCHAPV2) */
	int priority;			/* higher wins (default: file order) */
	int scan_ssid;			/* 1 = hidden SSID probe */
	int disabled;			/* 1 = profile present but disabled */
};

/* Parsed wirelessd.conf. An empty ifname means "auto" (first wlan* link
 * that nl80211/wpa_supplicant can drive; see uinit-wirelessd.c). */
struct uw_config {
	char ifname[IFNAMSIZ];
	char supplicant[UW_PATH_MAX];	/* wpa_supplicant binary ("" = search) */
	unsigned int connect_timeout;	/* seconds to wait for CONNECTED */
	unsigned int scan_interval;	/* seconds between scans (0 = on-demand) */
	enum uw_scan_mode scan_mode;
	int autoreconnect;		/* reconnect after roaming loss (default 1) */
	int nnets;
	struct uw_network nets[UW_MAX_NETWORKS];
};

/* One observed BSS from a scan (also the scan helper's output record). */
struct uw_scan_result {
	char ssid[UW_SSID_MAX + 1];	/* "" for hidden SSIDs */
	uint8_t bssid[UW_BSSID_LEN];
	int has_bssid;
	int signal_dbm;			/* negative dBm, e.g. -52 */
	int frequency;			/* MHz, e.g. 2412 / 5180 */
	int encrypted;			/* capability privacy bit set */
	char flags[64];			/* e.g. [WPA2-PSK-CCMP][ESS] */
};

/* Runtime state published atomically for uinit-netd / operators. */
struct uw_state {
	char ifname[IFNAMSIZ];
	int connected;			/* 1 once CTRL-EVENT-CONNECTED seen */
	char ssid[UW_SSID_MAX + 1];
	uint8_t bssid[UW_BSSID_LEN];
	int has_bssid;
	int frequency;
	int signal_dbm;
	int64_t updated_ms;
};

/* util.c (shared with uinit-netd; declared here for wirelessd-only TUs) */
extern volatile sig_atomic_t unet_stop_requested;
extern const char *unet_prog;
void unet_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int64_t unet_mono_ms(void);
void unet_sleep_ms(int64_t ms);
void unet_install_signal_handlers(void);

/* fs.c */
int unet_join_path(char *dst, size_t size, const char *root, const char *rel);
int unet_mkdirs(const char *path, mode_t mode);
int unet_write_file_atomic(const char *path, const char *data, size_t len,
			   mode_t mode);
int unet_remove_file(const char *path);
int unet_read_file(const char *path, char *buf, size_t size, size_t *len);

/* wireless-conf.c */
void uw_config_defaults(struct uw_config *c);
int uw_config_load(const char *path, struct uw_config *c,
		   char *err, size_t errlen);
int uw_validate_ssid(const char *s, size_t len);
int uw_format_bssid(const uint8_t bssid[UW_BSSID_LEN], char *buf, size_t size);
int uw_parse_bssid(const char *s, uint8_t bssid[UW_BSSID_LEN]);
/* Renders the wpa_supplicant.conf text for `c`. Returns 0 or -errno. */
int uw_render_supplicant_conf(const struct uw_config *c, char *buf,
			      size_t size, size_t *len);
/* Renders the run/network/wireless-state.conf text for `s`. */
int uw_render_state(const struct uw_state *s, char *buf, size_t size,
		    size_t *len);

/* supplicant.c - wpa_supplicant process + control-client backend.
 * All functions return 0 or a negative errno unless noted. */
struct uw_supplicant;
int uw_supplicant_start(const struct uw_config *cfg, const char *root,
			const char *conf_path, const char *ctrl_dir,
			struct uw_supplicant **out);
void uw_supplicant_stop(struct uw_supplicant *sup);
int uw_supplicant_connected(const struct uw_supplicant *sup);
/* Non-blocking event drain: returns 1 if any event was consumed. */
int uw_supplicant_poll_events(struct uw_supplicant *sup, int timeout_ms);
/* 1 while the child supplicant is running. Reaps it (WNOHANG) when it
 * has exited and returns 0 in that case, so the daemon loop can restart
 * it with backoff. Also 0 when there is no child. */
int uw_supplicant_alive(struct uw_supplicant *sup);
/* Issues SCAN / REASSOCIATE as needed. Returns 0 or -errno. */
int uw_supplicant_scan(struct uw_supplicant *sup);
int uw_supplicant_reconnect(struct uw_supplicant *sup);
/* Copies the current STATUS fields. Returns 0 or -errno. */
int uw_supplicant_status(struct uw_supplicant *sup, struct uw_state *out);
/* Best-effort RSSI from the control interface; -1 when unknown. */
int uw_supplicant_signal_dbm(struct uw_supplicant *sup);

#endif /* UINIT_WIRELESS_H */
