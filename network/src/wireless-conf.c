/*
 * wireless-conf.c - parsing for wirelessd.conf and rendering of the
 * wpa_supplicant.conf that uinit-wirelessd generates from it.
 *
 * wirelessd.conf is line oriented, "key = value", with '#' comments,
 * mirroring netd.conf (see conf.c). Network profiles use a wpa-style
 * block syntax:
 *
 *   interface = auto            # "auto" or a name such as wlan0
 *   supplicant = /usr/sbin/wpa_supplicant   # optional; PATH search if omitted
 *   connect_timeout = 30        # seconds to wait for association (5..180)
 *   scan_mode = on-demand       # or "periodic"
 *   scan_interval = 60          # seconds between scans when periodic (10..3600)
 *   autoreconnect = yes         # reconnect after roaming loss (default yes)
 *
 *   network {
 *       ssid = "HomeNet"
 *       psk = "correct horse battery staple"
 *       priority = 10
 *   }
 *
 *   network {
 *       ssid = "Cafe_Guest"
 *       keymgmt = NONE          # open network
 *   }
 *
 *   network {
 *       ssid = "CorpNet"
 *       keymgmt = WPA-EAP
 *       identity = "user@example.com"
 *       password = "..."
 *       phase1 = "peapver=0"
 *       phase2 = "auth=MSCHAPV2"
 *   }
 *
 * Rules enforced at load time mirror netd.conf: unknown keys are errors
 * reported with a line number, each network needs an ssid, PSK networks
 * need a psk of 8..63 characters (or a 64-hex-digit raw PSK), EAP
 * networks need an identity, and at most UW_MAX_NETWORKS profiles are
 * accepted. The rendered wpa_supplicant.conf is never edited by hand;
 * wirelessd regenerates it on every start so the on-disk secrets match
 * wirelessd.conf exactly.
 */
#include "uinit-wireless.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *trim(char *s)
{
	char *end;

	while (*s && isspace((unsigned char)*s))
		s++;
	end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1]))
		*--end = '\0';
	return s;
}

static int set_error(char *err, size_t errlen, int line, const char *msg)
{
	if (err && errlen) {
		if (line > 0)
			snprintf(err, errlen, "line %d: %s", line, msg);
		else
			snprintf(err, errlen, "%s", msg);
	}
	return -EINVAL;
}

/* SSIDs are 0..32 octets; an empty SSID is only meaningful for hidden
 * networks, which wirelessd.conf does not express, so it is rejected. */
int uw_validate_ssid(const char *s, size_t len)
{
	size_t i;

	if (len == 0 || len > UW_SSID_MAX)
		return -EINVAL;
	for (i = 0; i < len; i++) {
		if (s[i] == '"' || s[i] == '\n' || s[i] == '\r')
			return -EINVAL;
	}
	return 0;
}

int uw_format_bssid(const uint8_t bssid[UW_BSSID_LEN], char *buf, size_t size)
{
	int n = snprintf(buf, size, "%02x:%02x:%02x:%02x:%02x:%02x",
			 bssid[0], bssid[1], bssid[2], bssid[3], bssid[4],
			 bssid[5]);

	return (n < 0 || (size_t)n >= size) ? -ENOSPC : 0;
}

static int hexval(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

int uw_parse_bssid(const char *s, uint8_t bssid[UW_BSSID_LEN])
{
	int i;

	if (strlen(s) != 17)
		return -EINVAL;
	for (i = 0; i < UW_BSSID_LEN; i++) {
		int hi = hexval((unsigned char)s[i * 3]);
		int lo = hexval((unsigned char)s[i * 3 + 1]);

		if (hi < 0 || lo < 0)
			return -EINVAL;
		if (i < UW_BSSID_LEN - 1 && s[i * 3 + 2] != ':')
			return -EINVAL;
		bssid[i] = (uint8_t)(hi * 16 + lo);
	}
	return 0;
}

static int is_hex_string(const char *s, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		if (hexval((unsigned char)s[i]) < 0)
			return 0;
	return 1;
}

/* Removes one pair of surrounding double quotes, in place. Returns the
 * (possibly interior) string. A lone leading or trailing quote is an
 * error reported by the caller via the return value convention below:
 * returns NULL when quotes are unbalanced. */
static char *unquote(char *s)
{
	size_t len = strlen(s);

	if (len >= 2 && s[0] == '"' && s[len - 1] == '"') {
		s[len - 1] = '\0';
		return s + 1;
	}
	if (s[0] == '"' || (len > 0 && s[len - 1] == '"'))
		return NULL;
	return s;
}

void uw_config_defaults(struct uw_config *c)
{
	memset(c, 0, sizeof(*c));
	strcpy(c->ifname, "auto");
	c->connect_timeout = 30;
	c->scan_interval = 60;
	c->scan_mode = UW_SCAN_ON_DEMAND;
	c->autoreconnect = 1;
}

static int parse_uint_range(const char *value, unsigned long lo,
			    unsigned long hi, unsigned int *out)
{
	char *end;
	unsigned long v;

	errno = 0;
	v = strtoul(value, &end, 10);
	if (errno || end == value || *end != '\0' || v < lo || v > hi)
		return -EINVAL;
	*out = (unsigned int)v;
	return 0;
}

static int parse_int_range(const char *value, long lo, long hi, int *out)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(value, &end, 10);
	if (errno || end == value || *end != '\0' || v < lo || v > hi)
		return -EINVAL;
	*out = (int)v;
	return 0;
}

static int parse_bool(const char *value, int *out)
{
	if (!strcmp(value, "yes") || !strcmp(value, "true") || !strcmp(value, "1")) {
		*out = 1;
		return 0;
	}
	if (!strcmp(value, "no") || !strcmp(value, "false") || !strcmp(value, "0")) {
		*out = 0;
		return 0;
	}
	return -EINVAL;
}

static int finish_network(struct uw_network *n, int line, char *err,
			  size_t errlen)
{
	if (uw_validate_ssid(n->ssid, strlen(n->ssid)) < 0)
		return set_error(err, errlen, line, "network needs a valid ssid (1..32)");
	switch (n->keymgmt) {
	case UW_KEYMGMT_PSK: {
		size_t len = strlen(n->psk);

		if (!((len >= 8 && len <= UW_PSK_MAX) ||
		      (len == 64 && is_hex_string(n->psk, len))))
			return set_error(err, errlen, line,
					 "psk must be 8..63 characters or 64 hex digits");
		break;
	}
	case UW_KEYMGMT_WEP:
		if (!n->wep_key0[0])
			return set_error(err, errlen, line, "WEP network needs wep_key0");
		break;
	case UW_KEYMGMT_EAP:
		if (!n->identity[0])
			return set_error(err, errlen, line, "EAP network needs identity");
		break;
	case UW_KEYMGMT_OPEN:
		break;
	}
	return 0;
}

/* Parses the configuration text in place. */
static int parse_conf_text(char *text, struct uw_config *c, char *err,
			   size_t errlen)
{
	char *save = NULL;
	char *line;
	int lineno = 0;
	struct uw_network *cur = NULL;
	int cur_line = 0;

	for (line = strtok_r(text, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		char *eq, *key, *value;
		char *t;

		lineno++;
		/* A '#' inside a quoted value (e.g. a passphrase) is data,
		 * not a comment; only strip it outside quotes. */
		{
			int in_quote = 0;
			char *p;

			for (p = line; *p; p++) {
				if (*p == '"')
					in_quote = !in_quote;
				else if (*p == '#' && !in_quote) {
					*p = '\0';
					break;
				}
			}
		}
		line = trim(line);
		if (!*line)
			continue;
		t = trim(line);

		if (!cur) {
			if (!strcmp(t, "network {")) {
				if (c->nnets >= UW_MAX_NETWORKS)
					return set_error(err, errlen, lineno,
							 "too many networks (max 8)");
				cur = &c->nets[c->nnets];
				memset(cur, 0, sizeof(*cur));
				cur->keymgmt = UW_KEYMGMT_PSK;
				cur_line = lineno;
				continue;
			}
			if (!strcmp(t, "}"))
				return set_error(err, errlen, lineno,
						 "unexpected } outside network block");
		} else {
			if (!strcmp(t, "}")) {
				int r = finish_network(cur, cur_line, err, errlen);

				if (r < 0)
					return r;
				c->nnets++;
				cur = NULL;
				continue;
			}
			if (!strcmp(t, "network {"))
				return set_error(err, errlen, lineno,
						 "network block not closed");
		}

		eq = strchr(line, '=');
		if (!eq)
			return set_error(err, errlen, lineno, "expected key = value");
		*eq = '\0';
		key = trim(line);
		value = trim(eq + 1);

		if (!cur) {
			if (!strcmp(key, "interface")) {
				if (!*value || strlen(value) >= IFNAMSIZ ||
				    (strcmp(value, "auto") != 0 && strchr(value, '/')))
					return set_error(err, errlen, lineno,
							 "bad interface name");
				snprintf(c->ifname, sizeof(c->ifname), "%s", value);
			} else if (!strcmp(key, "supplicant")) {
				if (!*value || strlen(value) >= sizeof(c->supplicant))
					return set_error(err, errlen, lineno,
							 "bad supplicant path");
				snprintf(c->supplicant, sizeof(c->supplicant),
					 "%s", value);
			} else if (!strcmp(key, "connect_timeout")) {
				if (parse_uint_range(value, 5, 180,
						     &c->connect_timeout) < 0)
					return set_error(err, errlen, lineno,
							 "connect_timeout must be 5..180");
			} else if (!strcmp(key, "scan_mode")) {
				if (!strcmp(value, "on-demand") ||
				    !strcmp(value, "ondemand"))
					c->scan_mode = UW_SCAN_ON_DEMAND;
				else if (!strcmp(value, "periodic"))
					c->scan_mode = UW_SCAN_PERIODIC;
				else
					return set_error(err, errlen, lineno,
							 "scan_mode must be on-demand or periodic");
			} else if (!strcmp(key, "scan_interval")) {
				if (parse_uint_range(value, 10, 3600,
						     &c->scan_interval) < 0)
					return set_error(err, errlen, lineno,
							 "scan_interval must be 10..3600");
			} else if (!strcmp(key, "autoreconnect")) {
				if (parse_bool(value, &c->autoreconnect) < 0)
					return set_error(err, errlen, lineno,
							 "autoreconnect must be yes or no");
			} else {
				return set_error(err, errlen, lineno, "unknown key");
			}
			continue;
		}

		/* Inside a network block. */
		{
			char *v = unquote(value);

			if (!v)
				return set_error(err, errlen, lineno,
						 "unbalanced quotes");
			value = v;
		}
		if (!strcmp(key, "ssid")) {
			if (strlen(value) > UW_SSID_MAX)
				return set_error(err, errlen, lineno,
						 "ssid too long (max 32)");
			snprintf(cur->ssid, sizeof(cur->ssid), "%s", value);
		} else if (!strcmp(key, "bssid")) {
			if (uw_parse_bssid(value, cur->bssid) < 0)
				return set_error(err, errlen, lineno,
						 "bssid must be aa:bb:cc:dd:ee:ff");
			cur->bssid_set = 1;
		} else if (!strcmp(key, "psk")) {
			if (strlen(value) > UW_PSK_MAX && strlen(value) != 64)
				return set_error(err, errlen, lineno,
						 "psk too long (max 63, or 64 hex)");
			snprintf(cur->psk, sizeof(cur->psk), "%s", value);
			if (cur->keymgmt == UW_KEYMGMT_OPEN)
				cur->keymgmt = UW_KEYMGMT_PSK;
		} else if (!strcmp(key, "keymgmt")) {
			if (!strcmp(value, "WPA-PSK") || !strcmp(value, "psk"))
				cur->keymgmt = UW_KEYMGMT_PSK;
			else if (!strcmp(value, "NONE") || !strcmp(value, "none"))
				cur->keymgmt = UW_KEYMGMT_OPEN;
			else if (!strcmp(value, "WEP") || !strcmp(value, "wep"))
				cur->keymgmt = UW_KEYMGMT_WEP;
			else if (!strcmp(value, "WPA-EAP") || !strcmp(value, "eap"))
				cur->keymgmt = UW_KEYMGMT_EAP;
			else
				return set_error(err, errlen, lineno,
						 "keymgmt must be WPA-PSK, NONE, WEP or WPA-EAP");
		} else if (!strcmp(key, "wep_key0")) {
			if (strlen(value) >= sizeof(cur->wep_key0))
				return set_error(err, errlen, lineno,
						 "wep_key0 too long");
			snprintf(cur->wep_key0, sizeof(cur->wep_key0), "%s", value);
		} else if (!strcmp(key, "wep_tx_idx")) {
			int idx;

			if (parse_int_range(value, 0, 3, &idx) < 0)
				return set_error(err, errlen, lineno,
						 "wep_tx_idx must be 0..3");
			cur->wep_tx_idx = (uint8_t)idx;
		} else if (!strcmp(key, "identity")) {
			if (strlen(value) >= sizeof(cur->identity))
				return set_error(err, errlen, lineno,
						 "identity too long");
			snprintf(cur->identity, sizeof(cur->identity), "%s", value);
		} else if (!strcmp(key, "password")) {
			if (strlen(value) >= sizeof(cur->password))
				return set_error(err, errlen, lineno,
						 "password too long");
			snprintf(cur->password, sizeof(cur->password), "%s", value);
		} else if (!strcmp(key, "phase1")) {
			if (strlen(value) >= sizeof(cur->phase1))
				return set_error(err, errlen, lineno,
						 "phase1 too long");
			snprintf(cur->phase1, sizeof(cur->phase1), "%s", value);
		} else if (!strcmp(key, "phase2")) {
			if (strlen(value) >= sizeof(cur->phase2))
				return set_error(err, errlen, lineno,
						 "phase2 too long");
			snprintf(cur->phase2, sizeof(cur->phase2), "%s", value);
		} else if (!strcmp(key, "priority")) {
			if (parse_int_range(value, 0, 1000, &cur->priority) < 0)
				return set_error(err, errlen, lineno,
						 "priority must be 0..1000");
		} else if (!strcmp(key, "scan_ssid")) {
			if (parse_bool(value, &cur->scan_ssid) < 0)
				return set_error(err, errlen, lineno,
						 "scan_ssid must be yes or no");
		} else if (!strcmp(key, "disabled")) {
			if (parse_bool(value, &cur->disabled) < 0)
				return set_error(err, errlen, lineno,
						 "disabled must be yes or no");
		} else {
			return set_error(err, errlen, lineno, "unknown network key");
		}
	}

	if (cur)
		return set_error(err, errlen, cur_line, "network block not closed");
	return 0;
}

int uw_config_load(const char *path, struct uw_config *c, char *err,
		   size_t errlen)
{
	static char text[UW_CONF_MAX];
	size_t len;
	int r;

	uw_config_defaults(c);
	r = unet_read_file(path, text, sizeof(text), &len);
	if (r == -ENOENT)
		return 0;	/* No file: defaults, no networks (scan-only). */
	if (r < 0) {
		if (err && errlen)
			snprintf(err, errlen, "cannot read %s: %s", path,
				 strerror(-r));
		return r;
	}
	return parse_conf_text(text, c, err, errlen);
}

static int appendf(char *buf, size_t size, size_t *off, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf + *off, size - *off, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= size - *off)
		return -ENOSPC;
	*off += (size_t)n;
	return 0;
}

int uw_render_supplicant_conf(const struct uw_config *c, char *buf,
			      size_t size, size_t *len)
{
	size_t off = 0;
	int i, r;

	if ((r = appendf(buf, size, &off,
			 "# Generated by uinit-wirelessd from wirelessd.conf.\n"
			 "# Do not edit; changes here are overwritten on start.\n"
			 "ctrl_interface=%s\n"
			 "ctrl_interface_group=netdev\n"
			 "update_config=0\n"
			 "ap_scan=1\n",
			 UW_CTRL_DIR_REL)) < 0)
		return r;
	/* ctrl_interface above is rewritten by the caller to an absolute
	 * path below --root; see uinit-wirelessd.c. The relative form here
	 * keeps --check output readable without a root. */
	for (i = 0; i < c->nnets; i++) {
		const struct uw_network *n = &c->nets[i];
		char bssid[18];

		if ((r = appendf(buf, size, &off, "\nnetwork={\n")) < 0)
			return r;
		if ((r = appendf(buf, size, &off, "\tssid=\"%s\"\n", n->ssid)) < 0)
			return r;
		if (n->bssid_set) {
			if (uw_format_bssid(n->bssid, bssid, sizeof(bssid)) < 0)
				return -ENOSPC;
			if ((r = appendf(buf, size, &off, "\tbssid=%s\n", bssid)) < 0)
				return r;
		}
		switch (n->keymgmt) {
		case UW_KEYMGMT_OPEN:
			if ((r = appendf(buf, size, &off, "\tkey_mgmt=NONE\n")) < 0)
				return r;
			break;
		case UW_KEYMGMT_WEP:
			if ((r = appendf(buf, size, &off,
					 "\tkey_mgmt=NONE\n"
					 "\twep_key0=\"%s\"\n"
					 "\twep_tx_idx=%u\n",
					 n->wep_key0, n->wep_tx_idx)) < 0)
				return r;
			break;
		case UW_KEYMGMT_EAP:
			if ((r = appendf(buf, size, &off,
					 "\tkey_mgmt=WPA-EAP\n"
					 "\tidentity=\"%s\"\n",
					 n->identity)) < 0)
				return r;
			if (n->password[0] &&
			    (r = appendf(buf, size, &off, "\tpassword=\"%s\"\n",
					 n->password)) < 0)
				return r;
			if (n->phase1[0] &&
			    (r = appendf(buf, size, &off, "\tphase1=\"%s\"\n",
					 n->phase1)) < 0)
				return r;
			if (n->phase2[0] &&
			    (r = appendf(buf, size, &off, "\tphase2=\"%s\"\n",
					 n->phase2)) < 0)
				return r;
			break;
		case UW_KEYMGMT_PSK:
		default:
			/* A 64-hex-digit value is a raw PSK and must not be
			 * quoted; anything else is a passphrase. */
			if (strlen(n->psk) == 64 && is_hex_string(n->psk, 64)) {
				if ((r = appendf(buf, size, &off, "\tpsk=%s\n",
						 n->psk)) < 0)
					return r;
			} else if ((r = appendf(buf, size, &off, "\tpsk=\"%s\"\n",
						n->psk)) < 0) {
				return r;
			}
			break;
		}
		if (n->scan_ssid &&
		    (r = appendf(buf, size, &off, "\tscan_ssid=1\n")) < 0)
			return r;
		if (n->priority &&
		    (r = appendf(buf, size, &off, "\tpriority=%d\n",
				 n->priority)) < 0)
			return r;
		if (n->disabled &&
		    (r = appendf(buf, size, &off, "\tdisabled=1\n")) < 0)
			return r;
		if ((r = appendf(buf, size, &off, "}\n")) < 0)
			return r;
	}
	if (len)
		*len = off;
	return 0;
}

int uw_render_state(const struct uw_state *s, char *buf, size_t size,
		    size_t *len)
{
	size_t off = 0;
	int r;

	if ((r = appendf(buf, size, &off,
			 "# Written by uinit-wirelessd; do not edit.\n"
			 "interface=%s\n"
			 "connected=%s\n",
			 s->ifname[0] ? s->ifname : "none",
			 s->connected ? "yes" : "no")) < 0)
		return r;
	if (s->connected && s->ssid[0] &&
	    (r = appendf(buf, size, &off, "ssid=%s\n", s->ssid)) < 0)
		return r;
	if (s->connected && s->has_bssid) {
		char bssid[18];

		if (uw_format_bssid(s->bssid, bssid, sizeof(bssid)) < 0)
			return -ENOSPC;
		if ((r = appendf(buf, size, &off, "bssid=%s\n", bssid)) < 0)
			return r;
	}
	if (s->connected && s->frequency > 0 &&
	    (r = appendf(buf, size, &off, "frequency=%d\n", s->frequency)) < 0)
		return r;
	if (s->connected && s->signal_dbm != 0 &&
	    (r = appendf(buf, size, &off, "signal_dbm=%d\n", s->signal_dbm)) < 0)
		return r;
	if ((r = appendf(buf, size, &off, "updated_ms=%lld\n",
			 (long long)s->updated_ms)) < 0)
		return r;
	if (len)
		*len = off;
	return 0;
}
