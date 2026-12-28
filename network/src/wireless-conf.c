/*
 * wireless-conf.c - parse wirelessd.conf and render hostap engine config.
 * The initial built-in backend supports WPA/WPA2-Personal and open networks;
 * WEP, WPA-EAP, and external-supplicant settings are rejected explicitly.
 * Secret-bearing runtime config is generated atomically with mode 0600.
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

/* SSIDs are 1..32 octets; the line-oriented config does not express an empty
 * SSID, and CR/LF cannot be represented inside a value. */
int uw_validate_ssid(const char *s, size_t len)
{
	size_t i;

	if (len == 0 || len > UW_SSID_MAX)
		return -EINVAL;
	for (i = 0; i < len; i++) {
		if (s[i] == '\n' || s[i] == '\r')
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
				return set_error(err, errlen, lineno,
						 "supplicant setting removed; wirelessd uses its built-in engine");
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
				return set_error(err, errlen, lineno,
						 "WEP is unsupported by the built-in backend");
			else if (!strcmp(value, "WPA-EAP") || !strcmp(value, "eap"))
				return set_error(err, errlen, lineno,
						 "WPA-EAP is unsupported by the built-in backend");
			else
				return set_error(err, errlen, lineno,
						 "keymgmt must be WPA-PSK or NONE");
		} else if (!strcmp(key, "wep_key0") ||
			   !strcmp(key, "wep_tx_idx")) {
			return set_error(err, errlen, lineno,
					 "WEP settings are unsupported by the built-in backend");
		} else if (!strcmp(key, "identity") || !strcmp(key, "password") ||
			   !strcmp(key, "phase1") || !strcmp(key, "phase2")) {
			return set_error(err, errlen, lineno,
					 "WPA-EAP settings are unsupported by the built-in backend");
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

/* hostap decodes P-quoted SSIDs with printf_decode(). Escape bytes that
 * would otherwise terminate or alter the generated configuration value. */
static int append_pquoted(char *buf, size_t size, size_t *off,
			  const char *value)
{
	const unsigned char *p = (const unsigned char *)value;
	int r;

	if ((r = appendf(buf, size, off, "P\"")) < 0)
		return r;
	for (; *p; p++) {
		const char *escape = NULL;

		switch (*p) {
		case '"': escape = "\\\""; break;
		case '\\': escape = "\\\\"; break;
		case '\n': escape = "\\n"; break;
		case '\r': escape = "\\r"; break;
		case '\t': escape = "\\t"; break;
		case '\033': escape = "\\e"; break;
		default: break;
		}
		if (escape)
			r = appendf(buf, size, off, "%s", escape);
		else if (*p >= 32 && *p <= 126)
			r = appendf(buf, size, off, "%c", *p);
		else
			r = appendf(buf, size, off, "\\x%02x", (unsigned int)*p);
		if (r < 0)
			return r;
	}
	return appendf(buf, size, off, "\"");
}

int uw_render_engine_conf(const struct uw_config *c, char *buf, size_t size,
			  size_t *len)
{
	size_t off = 0;
	int i, r;

	if ((r = appendf(buf, size, &off,
			 "# Generated by uinit-wirelessd for the embedded hostap engine.\n"
			 "# Do not edit; changes here are overwritten on start.\n"
			 "ctrl_interface=%s\n"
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
		if ((r = appendf(buf, size, &off, "\tssid=")) < 0)
			return r;
		if ((r = append_pquoted(buf, size, &off, n->ssid)) < 0)
			return r;
		if ((r = appendf(buf, size, &off, "\n")) < 0)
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
		case UW_KEYMGMT_PSK:
		default:
			/* A 64-hex-digit value is a raw PSK and must not be
			 * quoted; anything else is a passphrase. */
				if (strlen(n->psk) == 64 && is_hex_string(n->psk, 64)) {
					if ((r = appendf(buf, size, &off, "\tpsk=%s\n",
							 n->psk)) < 0)
						return r;
				} else {
					if ((r = appendf(buf, size, &off, "\tpsk=\"%s\"\n",
							 n->psk)) < 0)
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
