/*
 * conf.c - parsing for netd.conf and resolv.conf-style nameserver lists.
 *
 * netd.conf is line oriented, "key = value", with '#' comments:
 *
 *   interface = auto            # or a name such as eth0
 *   method = dhcp               # or "static"
 *   address = 192.0.2.10/24     # static only
 *   gateway = 192.0.2.1         # static only, optional
 *   dns = 192.0.2.53            # static only, repeatable (max 4)
 *   dhcp_timeout = 10           # seconds per DHCP attempt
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
	c->dhcp_timeout = 10;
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

static int add_dns(struct unet_config *c, const char *value)
{
	if (c->ndns >= UNET_MAX_DNS)
		return -E2BIG;
	if (unet_parse_ipv4(value, &c->dns[c->ndns]) < 0)
		return -EINVAL;
	c->ndns++;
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
		} else if (!strcmp(key, "dns")) {
			have_static_fields = 1;
			if (add_dns(c, value) < 0)
				return set_error(err, errlen, lineno,
						 "dns must be an IPv4 address (max 4)");
		} else if (!strcmp(key, "dhcp_timeout")) {
			char *end;
			unsigned long v;

			errno = 0;
			v = strtoul(value, &end, 10);
			if (errno || end == value || *end || v < 1 || v > 120)
				return set_error(err, errlen, lineno,
						 "dhcp_timeout must be 1..120");
			c->dhcp_timeout = (unsigned int)v;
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
	} else if (have_static_fields) {
		return set_error(err, errlen, 0,
				 "address/gateway/dns require method = static");
	}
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
int unet_parse_resolv(const char *text, struct in_addr *dns, int max)
{
	char copy[UNET_CONF_MAX];
	char *save = NULL, *line;
	int n = 0;

	snprintf(copy, sizeof(copy), "%s", text);
	for (line = strtok_r(copy, "\n", &save); line && n < max;
	     line = strtok_r(NULL, "\n", &save)) {
		char *p = trim(line);
		struct in_addr a;

		if (strncmp(p, "nameserver", 10) != 0 || !isspace((unsigned char)p[10]))
			continue;
		p = trim(p + 10);
		if (unet_parse_ipv4(p, &a) == 0)
			dns[n++] = a;
	}
	return n;
}
