/*
 * uinit-wireless.h - declarations for Urados wireless support.
 *
 * uinit-wirelessd owns station association through the BSD-licensed hostap
 * WPA engine embedded in its worker thread. It uses a private Unix control
 * socket for status and commands; it does not run the system wpa_supplicant
 * program. The first release supports WPA/WPA2-Personal and open networks.
 *
 * uinit-wlan-scan is an optional standalone nl80211 scanning helper. Both it
 * and the embedded station engine dynamically link libnl (LGPL-2.1); the
 * wireless daemon also dynamically links OpenSSL libcrypto (Apache-2.0 for
 * OpenSSL 3). Notices and license texts are shipped with the distribution.
 * See docs/WIRELESS.md and network/THIRD-PARTY-LICENSES.md.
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
#define UW_ENGINE_CONF_REL  "run/network/wireless-engine.conf"
#define UW_CTRL_DIR_REL     "run/network/wpa_ctrl"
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
	UW_KEYMGMT_PSK = 0,	/* WPA/WPA2-Personal */
	UW_KEYMGMT_OPEN = 1	/* unauthenticated open network */
};

enum uw_scan_mode {
	UW_SCAN_ON_DEMAND = 0,	/* scan only via the scan helper */
	UW_SCAN_PERIODIC = 1	/* also scan on an interval while disconnected */
};

/* One configured network (one `network { ... }` profile in the generated
 * hostap config). SSIDs and PSKs are kept in memory and a mode-0600 config. */
struct uw_network {
	char ssid[UW_SSID_MAX + 1];
	uint8_t bssid_set;
	uint8_t bssid[UW_BSSID_LEN];
	enum uw_keymgmt keymgmt;
	char psk[65];			/* passphrase (8..63) or 64-hex raw PSK */
	int priority;			/* higher wins (default: file order) */
	int scan_ssid;			/* 1 = hidden SSID probe */
	int disabled;			/* 1 = profile present but disabled */
};

struct uw_config {
	char ifname[IFNAMSIZ];
	unsigned int connect_timeout;	/* seconds to wait for CONNECTED */
	unsigned int scan_interval;	/* seconds between scans (0 = on-demand) */
	enum uw_scan_mode scan_mode;
	int autoreconnect;		/* reconnect after roaming loss (default 1) */
	int nnets;
	struct uw_network nets[UW_MAX_NETWORKS];
};

/* One observed BSS from a scan helper result. */
struct uw_scan_result {
	char ssid[UW_SSID_MAX + 1];	/* "" for hidden SSIDs */
	uint8_t bssid[UW_BSSID_LEN];
	int has_bssid;
	int signal_dbm;			/* negative dBm, e.g. -52 */
	int frequency;			/* MHz, e.g. 2412 / 5180 */
	int encrypted;			/* capability privacy bit set */
	char flags[64];		/* e.g. [WPA2-PSK-CCMP][ESS] */
};

struct uw_state {
	char ifname[IFNAMSIZ];
	int connected;
	char ssid[UW_SSID_MAX + 1];
	uint8_t bssid[UW_BSSID_LEN];
	int has_bssid;
	int frequency;
	int signal_dbm;
	int64_t updated_ms;
};

/* util.c */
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
int uw_config_load(const char *path, struct uw_config *c, char *err,
		   size_t errlen);
int uw_validate_ssid(const char *s, size_t len);
int uw_format_bssid(const uint8_t bssid[UW_BSSID_LEN], char *buf, size_t size);
int uw_parse_bssid(const char *s, uint8_t bssid[UW_BSSID_LEN]);
int uw_render_engine_conf(const struct uw_config *c, char *buf, size_t size,
			  size_t *len);
int uw_render_state(const struct uw_state *s, char *buf, size_t size,
		    size_t *len);

/* Embedded hostap adapter; runs in the worker thread with an owned eloop. */
int uw_hostap_embedded_run(const char *ifname, const char *confname,
			   int stop_fd);

/* supplicant.c compatibility façade for the embedded engine. */
struct uw_supplicant;
int uw_supplicant_start(const struct uw_config *cfg, const char *root,
			const char *conf_path, const char *ctrl_dir,
			struct uw_supplicant **out);
void uw_supplicant_stop(struct uw_supplicant *sup);
int uw_supplicant_connected(const struct uw_supplicant *sup);
int uw_supplicant_poll_events(struct uw_supplicant *sup, int timeout_ms);
int uw_supplicant_alive(struct uw_supplicant *sup);
int uw_supplicant_scan(struct uw_supplicant *sup);
int uw_supplicant_reconnect(struct uw_supplicant *sup);
int uw_supplicant_status(struct uw_supplicant *sup, struct uw_state *out);
int uw_supplicant_signal_dbm(struct uw_supplicant *sup);

#endif /* UINIT_WIRELESS_H */
