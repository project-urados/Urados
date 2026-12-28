/*
 * conf.c - parsing for netd.conf and resolv.conf-style nameserver lists.
 *
 * netd.conf is line oriented, "key = value", with '#' comments:
 *
 *   interface = auto            # or a name such as eth0
 *   method = dhcp               # or "static"
 *   address = 192.0.2.10/24     # static only (IPv4)
 *   gateway = 192.0.2.1         # static only, optional (IPv4)
 *   address6 = 2001:db8::10/64  # static only (IPv6), optional
 *   gateway6 = fe80::1          # static only, optional (IPv6)
 *   ipv6 = auto|off|slaac|static  # IPv6 acquisition (default auto)
 *   dns = 192.0.2.53            # repeatable (max 4), either family,
 *   dns = 2001:db8::53          #   "%scope" allowed for link-local v6
 *   dhcp_timeout = 10           # seconds per DHCP attempt
 *
 * method=dhcp acquires IPv4 with DHCPv4 and IPv6 with SLAAC (unless
 * ipv6=off or ipv6=static). Explicit dns= entries override the DNS
 * servers learned from DHCP/RA. method=static requires address + dns,
 * and IPv6 is off unless address6 or ipv6=slaac is given.
 */
#include "uinit-net.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void unet_config_defaults(struct unet_config *c)
{
	memset(c, 0, sizeof(*c));
	strcpy(c->ifname, "auto");
	c->method = UNET_METHOD_DHCP;
	c->prefixlen = 0;
	c->prefixlen6 = 0;
	c->ipv6 = UNET_IPV6_AUTO;
	c->dhcp_timeout = 10;
}

/* A domain is dot-separated labels (1..63 bytes) of letters, digits and
 * hyphens, not starting or ending with a hyphen; total length 1..253.
 * A single trailing dot is accepted and ignored by callers that copy. */
int unet_valid_domain(const char *s)
{
	size_t len, i, label_start;

	if (!s || !*s)
		return -EINVAL;
	len = strlen(s);
	if (len > UNET_DOMAIN_MAX)
		return -EINVAL;
	if (s[len - 1] == '.')
		len--;
	if (len == 0 || len > UNET_DOMAIN_MAX)
		return -EINVAL;
	label_start = 0;
	for (i = 0; i <= len; i++) {
		if (i == len || s[i] == '.') {
			size_t llen = i - label_start;

			if (llen == 0 || llen > 63)
				return -EINVAL;
			if (s[label_start] == '-' || s[i - 1] == '-')
				return -EINVAL;
			label_start = i + 1;
			continue;
		}
		if (!isalnum((unsigned char)s[i]) && s[i] != '-')
			return -EINVAL;
	}
	return 0;
}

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

int unet_parse_ipv4(const char *s, struct in_addr *out)
{
	if (inet_pton(AF_INET, s, out) != 1)
		return -EINVAL;
	return 0;
}

int unet_parse_ipv6(const char *s, struct in6_addr *out)
{
	if (inet_pton(AF_INET6, s, out) != 1)
		return -EINVAL;
	return 0;
}

/* Parses "a.b.c.d/len". The prefix length must be 0..32. */
int unet_parse_cidr(const char *s, struct in_addr *addr, int *prefixlen)
{
	char buf[INET_ADDRSTRLEN + 4];
	const char *slash = strchr(s, '/');
	char *end;
	long n;

	if (!slash || (size_t)(slash - s) >= sizeof(buf))
		return -EINVAL;
	memcpy(buf, s, (size_t)(slash - s));
	buf[slash - s] = '\0';
	if (unet_parse_ipv4(buf, addr) < 0)
		return -EINVAL;

	errno = 0;
	n = strtol(slash + 1, &end, 10);
	if (errno || end == slash + 1 || *end != '\0' || n < 0 || n > 32)
		return -EINVAL;
	*prefixlen = (int)n;
	return 0;
}

/* Parses "aaaa::bbbb/len". The prefix length must be 0..128. */
int unet_parse_cidr6(const char *s, struct in6_addr *addr, int *prefixlen)
{
	char buf[INET6_ADDRSTRLEN + 4];
	const char *slash = strrchr(s, '/');
	char *end;
	long n;

	if (!slash || (size_t)(slash - s) >= sizeof(buf))
		return -EINVAL;
	memcpy(buf, s, (size_t)(slash - s));
	buf[slash - s] = '\0';
	if (unet_parse_ipv6(buf, addr) < 0)
		return -EINVAL;

	errno = 0;
	n = strtol(slash + 1, &end, 10);
	if (errno || end == slash + 1 || *end != '\0' || n < 0 || n > 128)
		return -EINVAL;
	*prefixlen = (int)n;
	return 0;
}

int unet_parse_ip(const char *s, struct unet_addr *out)
{
	char buf[INET6_ADDRSTRLEN + IFNAMSIZ + 2];
	const char *pct;
	size_t len = strlen(s);

	memset(out, 0, sizeof(*out));
	if (len >= sizeof(buf))
		return -EINVAL;
	pct = strchr(s, '%');
	if (pct) {
		size_t alen = (size_t)(pct - s);

		memcpy(buf, s, alen);
		buf[alen] = '\0';
		if (alen == 0 || !pct[1] || strlen(pct + 1) >= sizeof(out->scope))
			return -EINVAL;
		if (unet_parse_ipv6(buf, &out->addr.v6) < 0)
			return -EINVAL;
		snprintf(out->scope, sizeof(out->scope), "%s", pct + 1);
		out->family = AF_INET6;
		return 0;
	}
	if (unet_parse_ipv4(s, &out->addr.v4) == 0) {
		out->family = AF_INET;
		return 0;
	}
	if (unet_parse_ipv6(s, &out->addr.v6) == 0) {
		out->family = AF_INET6;
		return 0;
	}
	return -EINVAL;
}

char *unet_addr_to_str(const struct unet_addr *a, char *buf, size_t size)
{
	if (a->family == AF_INET6) {
		inet_ntop(AF_INET6, &a->addr.v6, buf, size);
		if (a->scope[0]) {
			size_t l = strlen(buf);

			snprintf(buf + l, size > l ? size - l : 0, "%%%s", a->scope);
		}
	} else {
		inet_ntop(AF_INET, &a->addr.v4, buf, size);
	}
	return buf;
}

static int add_dns(struct unet_config *c, const char *value)
{
	struct unet_addr a;
	int nconf = 0, i;

	for (i = 0; i < c->ndns; i++)
		if (c->dns[i].family != 0)
			nconf++;
	if (nconf >= UNET_MAX_CONF_DNS || c->ndns >= UNET_MAX_DNS)
		return -E2BIG;
	if (unet_parse_ip(value, &a) < 0)
		return -EINVAL;
	c->dns[c->ndns++] = a;
	return 0;
}

/* line 0 means the message describes the whole file. */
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

/* Parses the configuration text in place. */
static int parse_conf_text(char *text, struct unet_config *c, char *err,
			   size_t errlen)
{
	char *save = NULL;
	char *line;
	int lineno = 0;
	int have_static_fields = 0;

	for (line = strtok_r(text, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		char *hash, *eq, *key, *value;
		int r = 0;

		lineno++;
		hash = strchr(line, '#');
		if (hash)
			*hash = '\0';
		line = trim(line);
		if (!*line)
			continue;

		eq = strchr(line, '=');
		if (!eq)
			return set_error(err, errlen, lineno, "expected key = value");
		*eq = '\0';
		key = trim(line);
		value = trim(eq + 1);

		if (!strcmp(key, "interface")) {
			if (!*value || strlen(value) >= IFNAMSIZ)
				return set_error(err, errlen, lineno, "bad interface name");
			if (strcmp(value, "auto") != 0 && strchr(value, '/'))
				return set_error(err, errlen, lineno, "bad interface name");
			snprintf(c->ifname, sizeof(c->ifname), "%s", value);
		} else if (!strcmp(key, "method")) {
			if (!strcmp(value, "dhcp"))
				c->method = UNET_METHOD_DHCP;
			else if (!strcmp(value, "static"))
				c->method = UNET_METHOD_STATIC;
			else
				return set_error(err, errlen, lineno,
						 "method must be dhcp or static");
		} else if (!strcmp(key, "address")) {
			have_static_fields = 1;
			r = unet_parse_cidr(value, &c->address, &c->prefixlen);
			if (r < 0)
				return set_error(err, errlen, lineno,
						 "address must be a.b.c.d/len");
			c->has_address = 1;
		} else if (!strcmp(key, "gateway")) {
			have_static_fields = 1;
			if (unet_parse_ipv4(value, &c->gateway) < 0)
				return set_error(err, errlen, lineno, "bad gateway");
			c->has_gateway = 1;
		} else if (!strcmp(key, "address6")) {
			have_static_fields = 1;
			r = unet_parse_cidr6(value, &c->address6, &c->prefixlen6);
			if (r < 0)
				return set_error(err, errlen, lineno,
						 "address6 must be ipv6/len");
			c->has_address6 = 1;
		} else if (!strcmp(key, "gateway6")) {
			have_static_fields = 1;
			struct unet_addr a;

			if (unet_parse_ip(value, &a) < 0 || a.family != AF_INET6)
				return set_error(err, errlen, lineno, "bad gateway6");
			c->gateway6 = a.addr.v6;
			c->has_gateway6 = 1;
		} else if (!strcmp(key, "ipv6")) {
			if (!strcmp(value, "auto"))
				c->ipv6 = UNET_IPV6_AUTO;
			else if (!strcmp(value, "off"))
				c->ipv6 = UNET_IPV6_OFF;
			else if (!strcmp(value, "slaac"))
				c->ipv6 = UNET_IPV6_SLAAC;
			else if (!strcmp(value, "static"))
				c->ipv6 = UNET_IPV6_STATIC;
			else
				return set_error(err, errlen, lineno,
						 "ipv6 must be auto, off, slaac or static");
		} else if (!strcmp(key, "dns")) {
			if (add_dns(c, value) < 0)
				return set_error(err, errlen, lineno,
						 "dns must be an IP address (max 4)");
		} else if (!strcmp(key, "dhcp_timeout")) {
			char *end;
			unsigned long v;

			errno = 0;
			v = strtoul(value, &end, 10);
			if (errno || end == value || *end || v < 1 || v > 120)
				return set_error(err, errlen, lineno,
						 "dhcp_timeout must be 1..120");
			c->dhcp_timeout = (unsigned int)v;
		} else if (!strcmp(key, "search") || !strcmp(key, "domain")) {
			/* Repeatable; "domain" is the single-domain form. */
			char *p = value, *tok;

			if (c->nsearch >= UNET_MAX_SEARCH)
				return set_error(err, errlen, lineno,
						 "too many search domains (max 6)");
			while ((tok = strtok_r(p, " \t", &p)) != NULL) {
				size_t dl = strlen(tok);

				if (dl && tok[dl - 1] == '.')
					tok[dl - 1] = '\0';
				if (unet_valid_domain(tok) < 0)
					return set_error(err, errlen, lineno,
							 "bad search domain");
				if (c->nsearch >= UNET_MAX_SEARCH)
					return set_error(err, errlen, lineno,
							 "too many search domains (max 6)");
				snprintf(c->search[c->nsearch++],
					 sizeof(c->search[0]), "%s", tok);
				if (!p || !*p)
					break;
			}
			if (!*value)
				return set_error(err, errlen, lineno,
						 "bad search domain");
		} else {
			return set_error(err, errlen, lineno, "unknown key");
		}
	}

	/* Whole-file checks: no single line is at fault, so report without one. */
	if (c->method == UNET_METHOD_STATIC) {
		if (!c->has_address)
			return set_error(err, errlen, 0,
					 "static method requires address");
		if (c->ndns == 0)
			return set_error(err, errlen, 0,
					 "static method requires at least one dns");
		if (c->ipv6 == UNET_IPV6_STATIC && !c->has_address6)
			return set_error(err, errlen, 0,
					 "ipv6 = static requires address6");
		if (c->ipv6 == UNET_IPV6_SLAAC && c->has_address6)
			return set_error(err, errlen, 0,
					 "address6 requires ipv6 = static or auto");
	} else if (have_static_fields) {
		return set_error(err, errlen, 0,
				 "address/gateway require method = static");
	}
	/* address6 with method=dhcp is a static field; ipv6=slaac/off are fine. */
	if (c->method == UNET_METHOD_DHCP && c->has_address6)
		return set_error(err, errlen, 0,
				 "address6 requires method = static");
	return 0;
}

int unet_config_load(const char *path, struct unet_config *c, char *err,
		     size_t errlen)
{
	static char text[UNET_CONF_MAX];
	size_t len;
	int r;

	unet_config_defaults(c);
	r = unet_read_file(path, text, sizeof(text), &len);
	if (r == -ENOENT)
		return 0;	/* No file: DHCP on auto-selected link. */
	if (r < 0) {
		if (err && errlen)
			snprintf(err, errlen, "cannot read %s: %s", path,
				 strerror(-r));
		return r;
	}
	return parse_conf_text(text, c, err, errlen);
}

/* Extracts "nameserver ADDR" entries from resolv.conf-style text. */
int unet_parse_resolv(const char *text, struct unet_addr *dns, int max)
{
	char copy[UNET_CONF_MAX];
	char *save = NULL, *line;
	int n = 0;

	snprintf(copy, sizeof(copy), "%s", text);
	for (line = strtok_r(copy, "\n", &save); line && n < max;
	     line = strtok_r(NULL, "\n", &save)) {
		char *p = trim(line);
		struct unet_addr a;

		if (strncmp(p, "nameserver", 10) != 0 || !isspace((unsigned char)p[10]))
			continue;
		p = trim(p + 10);
		if (unet_parse_ip(p, &a) == 0)
			dns[n++] = a;
	}
	return n;
}
