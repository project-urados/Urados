/*
 * uinit-netd - Urados network manager (IPv4 + IPv6, wired Ethernet only).
 *
 * Lifecycle, run in the foreground so Uinit can supervise it:
 *
 *   1. Read netd.conf (optional; defaults to DHCPv4 + SLAAC on an
 *      auto-selected link).
 *   2. Pick the link: the configured name, or the first non-loopback Ethernet
 *      link with a MAC address when set to "auto".
 *   3. Wait for carrier, bring the link up, and obtain configuration:
 *      IPv4 from static settings or a DHCPv4 lease; IPv6 from static
 *      settings or SLAAC Router Advertisements (see ipv6.c), according to
 *      the ipv6= setting. DHCPv4 replies are received on an AF_PACKET
 *      socket, so strict reverse-path filtering cannot drop them before
 *      the link has an address (see dhcp.c).
 *   4. Install the addresses and default routes, and publish the upstream
 *      DNS servers to run/network/upstream-dns.conf for uinit-resolved.
 *   5. Renew DHCPv4 leases at T1 and track RA lifetimes. Lost carrier or a
 *      lapsed lease withdraws the configuration and returns to step 3.
 *   6. On SIGTERM/SIGINT, withdraw the configuration and exit 0.
 *
 * Wireless and resolv.conf updates are out of scope.
 */
#include "uinit-net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/if.h>
#include <linux/if_arp.h>
#include <linux/rtnetlink.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NETD_VERSION        "0.3.0"
#define NETD_MAX_LINKS      32
#define NETD_RETRY_MS       5000
#define NETD_TICK_MS        1000
#define NETD_RA_POLL_MS     1000

enum netd_state {
	NETD_WAIT_LINK = 0,
	NETD_ACQUIRE,
	NETD_BOUND
};

struct netd {
	struct unet_config cfg;
	struct unet_nl *nl;
	enum netd_state state;
	int verbose;
	char root[UNET_PATH_MAX];
	char upstream_path[UNET_PATH_MAX];
	char run_dir[UNET_PATH_MAX];
	char resolv_path[UNET_PATH_MAX];
	char flush_path[UNET_PATH_MAX];

	/* Current link and applied configuration. */
	struct unet_link link;
	int have_link;
	struct unet_netcfg net;		/* last applied configuration */
	struct unet_netcfg dhcp_net;	/* IPv4 part from DHCP/static */
	struct unet_v6cfg v6;		/* current SLAAC configuration */
	struct unet_ra *ra;
	int64_t renew_at_ms;	/* DHCP: when to renew (T1) */
	int64_t expire_ms;	/* DHCP: when the lease lapses */
	int64_t retry_at_ms;	/* earliest next acquisition/renewal attempt */
};

static void usage(FILE *out)
{
	fprintf(out,
		"Usage: uinit-netd [--root DIR] [--check] [-v] [--help] [--version]\n"
		"\n"
		"  --root DIR  read config and write state below DIR (staging/tests)\n"
		"  --check     validate netd.conf and exit without touching the network\n"
		"  -v          trace link selection and lease handling\n");
}

static int load_config(struct netd *d, char *err, size_t errlen)
{
	char path[UNET_PATH_MAX];
	int r = unet_join_path(path, sizeof(path), d->root, UNET_CONF_REL);

	if (r < 0)
		return r;
	return unet_config_load(path, &d->cfg, err, errlen);
}

static const char *ipv6_mode_name(enum unet_ipv6_mode m)
{
	switch (m) {
	case UNET_IPV6_OFF:
		return "off";
	case UNET_IPV6_SLAAC:
		return "slaac";
	case UNET_IPV6_STATIC:
		return "static";
	default:
		return "auto";
	}
}

static void print_config(const struct unet_config *c)
{
	char a[INET_ADDRSTRLEN], g[INET_ADDRSTRLEN], buf[INET6_ADDRSTRLEN + IFNAMSIZ + 2];
	int i;

	printf("interface: %s\n", c->ifname);
	printf("method: %s\n", c->method == UNET_METHOD_DHCP ? "dhcp" : "static");
	printf("ipv6: %s\n", ipv6_mode_name(c->ipv6));
	if (c->has_address) {
		inet_ntop(AF_INET, &c->address, a, sizeof(a));
		printf("address: %s/%d\n", a, c->prefixlen);
	}
	if (c->has_gateway) {
		inet_ntop(AF_INET, &c->gateway, g, sizeof(g));
		printf("gateway: %s\n", g);
	}
	if (c->has_address6) {
		inet_ntop(AF_INET6, &c->address6, a, sizeof(a));
		printf("address6: %s/%d\n", a, c->prefixlen6);
	}
	if (c->has_gateway6) {
		inet_ntop(AF_INET6, &c->gateway6, g, sizeof(g));
		printf("gateway6: %s\n", g);
	}
	for (i = 0; i < c->ndns; i++) {
		unet_addr_to_str(&c->dns[i], buf, sizeof(buf));
		printf("dns: %s\n", buf);
	}
	for (i = 0; i < c->nsearch; i++)
		printf("search: %s\n", c->search[i]);
	printf("dhcp_timeout: %u\n", c->dhcp_timeout);
}

/* Finds the link to manage. Returns 0 with *out set, or -ENODEV. */
static int select_link(struct netd *d, struct unet_link *out)
{
	struct unet_link links[NETD_MAX_LINKS];
	int n = 0, i, r;

	r = unet_nl_list_links(d->nl, links, NETD_MAX_LINKS, &n);
	if (r < 0)
		return r;

	for (i = 0; i < n; i++) {
		struct unet_link *l = &links[i];

		if (strcmp(d->cfg.ifname, "auto") == 0) {
			if (!strcmp(l->name, "lo") || l->arphrd != ARPHRD_ETHER ||
			    l->mac_len != 6)
				continue;
			*out = *l;
			return 0;
		}
		if (!strcmp(l->name, d->cfg.ifname)) {
			if (l->arphrd != ARPHRD_ETHER || l->mac_len != 6) {
				unet_log("interface %s is not an Ethernet link",
					 l->name);
				return -ENODEV;
			}
			*out = *l;
			return 0;
		}
	}
	return -ENODEV;
}

/* Refreshes the cached flags for the current link. Returns -ENODEV if gone. */
static int refresh_link(struct netd *d)
{
	struct unet_link links[NETD_MAX_LINKS];
	int n = 0, i, r;

	r = unet_nl_list_links(d->nl, links, NETD_MAX_LINKS, &n);
	if (r < 0)
		return r;
	for (i = 0; i < n; i++) {
		if (links[i].index == d->link.index) {
			d->link.flags = links[i].flags;
			return 0;
		}
	}
	return -ENODEV;
}

static int carrier_up(const struct unet_link *l)
{
	return (l->flags & IFF_LOWER_UP) != 0;
}

/* Whether IPv6 comes from SLAAC under the current configuration. */
static int ipv6_wants_slaac(const struct netd *d)
{
	if (d->cfg.ipv6 == UNET_IPV6_OFF || d->cfg.ipv6 == UNET_IPV6_STATIC)
		return 0;
	if (d->cfg.ipv6 == UNET_IPV6_SLAAC)
		return 1;
	/* AUTO: SLAAC with DHCP; with static IPv4 only when no static IPv6
	 * address was given (address6 promotes AUTO to static). */
	return d->cfg.method == UNET_METHOD_DHCP || !d->cfg.has_address6;
}

static int ipv6_wants_static(const struct netd *d)
{
	if (d->cfg.ipv6 == UNET_IPV6_STATIC)
		return 1;
	return d->cfg.ipv6 == UNET_IPV6_AUTO && d->cfg.method == UNET_METHOD_STATIC &&
	       d->cfg.has_address6;
}

static void write_upstream(struct netd *d)
{
	char text[UNET_CONF_MAX];
	size_t off = 0;
	int i;

	text[0] = '\0';
	for (i = 0; i < d->net.ndns; i++) {
		char a[INET6_ADDRSTRLEN + IFNAMSIZ + 2];

		unet_addr_to_str(&d->net.dns[i], a, sizeof(a));
		off += (size_t)snprintf(text + off, sizeof(text) - off,
					"nameserver %s\n", a);
	}
	if (unet_write_file_atomic(d->upstream_path, text, off, 0644) < 0)
		unet_log("warning: cannot write %s", d->upstream_path);
}

/* Publishes /etc/resolv.conf for stub-resolver clients: the loopback
 * resolver first (so caching and DNSSEC validation apply), then the
 * upstream servers directly as a fallback if the resolver is down, plus
 * any search domains. Only written when DNS servers exist; removed on
 * withdrawal. The parent directory is created best-effort. */
static void write_resolv_conf(struct netd *d)
{
	char text[UNET_CONF_MAX];
	char dir[UNET_PATH_MAX];
	size_t off = 0;
	int i;

	if (d->net.ndns == 0)
		return;
	off += (size_t)snprintf(text + off, sizeof(text) - off,
				"# Written by uinit-netd; do not edit.\n");
	if (d->net.nsearch > 0) {
		off += (size_t)snprintf(text + off, sizeof(text) - off, "search");
		for (i = 0; i < d->net.nsearch; i++)
			off += (size_t)snprintf(text + off, sizeof(text) - off,
						" %s", d->net.search[i]);
		off += (size_t)snprintf(text + off, sizeof(text) - off, "\n");
	}
	off += (size_t)snprintf(text + off, sizeof(text) - off,
				"nameserver 127.0.0.53\n");
	for (i = 0; i < d->net.ndns; i++) {
		char a[INET6_ADDRSTRLEN + IFNAMSIZ + 2];

		unet_addr_to_str(&d->net.dns[i], a, sizeof(a));
		off += (size_t)snprintf(text + off, sizeof(text) - off,
					"nameserver %s\n", a);
	}
	off += (size_t)snprintf(text + off, sizeof(text) - off,
				"options edns0\n");
	snprintf(dir, sizeof(dir), "%s", d->resolv_path);
	{
		char *slash = strrchr(dir, '/');

		if (slash)
			*slash = '\0';
		unet_mkdirs(dir, 0755);
	}
	if (unet_write_file_atomic(d->resolv_path, text, off, 0644) < 0)
		unet_log("warning: cannot write %s", d->resolv_path);
}

/* Asks uinit-resolved to drop its cache. The resolver polls for this
 * file (mtime change) and flushes without needing a signal channel. */
static void flush_resolver_cache(struct netd *d)
{
	char run_dir[UNET_PATH_MAX];
	const char *s = "flush\n";

	snprintf(run_dir, sizeof(run_dir), "%s", d->flush_path);
	{
		char *slash = strrchr(run_dir, '/');

		if (slash)
			*slash = '\0';
		unet_mkdirs(run_dir, 0755);
	}
	if (unet_write_file_atomic(d->flush_path, s, strlen(s), 0644) < 0 &&
	    d->verbose)
		unet_log("warning: cannot write %s", d->flush_path);
}

/*
 * Withdraws published DNS and removes the addresses and default routes
 * this daemon installed. Only the managed IPv6 address is deleted (a
 * flush would also remove the kernel's link-local address).
 */
static void withdraw(struct netd *d)
{
	int had_config = d->net.has_address || d->net.has_address6;

	if (!d->have_link)
		return;
	unet_remove_file(d->upstream_path);
	unet_remove_file(d->resolv_path);
	unet_nl_route_default4_del(d->nl, d->link.index);
	unet_nl_route_default6_del(d->nl, d->link.index);
	unet_nl_addr_flush4(d->nl, d->link.index);
	if (d->net.has_address6)
		unet_nl_addr_del6(d->nl, d->link.index, &d->net.address6,
				  d->net.prefixlen6);
	if (had_config)
		unet_log("configuration withdrawn from %s", d->link.name);
	memset(&d->net, 0, sizeof(d->net));
}

/* Builds the combined configuration to apply from the IPv4 part and the
 * current IPv6 part (static or SLAAC). Explicit dns=/search= entries in
 * netd.conf override the learned DNS servers; search domains are merged
 * config first, then DHCP lease, then RA DNSSL. */
static void compose_netcfg(struct netd *d, struct unet_netcfg *out)
{
	int i;
	char lease_search[UNET_MAX_SEARCH][UNET_DOMAIN_MAX + 1];
	int nlease_search;

	*out = d->dhcp_net;
	nlease_search = out->nsearch;
	memcpy(lease_search, out->search, sizeof(lease_search));
	out->nsearch = 0;
	for (i = 0; i < d->cfg.nsearch && out->nsearch < UNET_MAX_SEARCH; i++)
		snprintf(out->search[out->nsearch++],
			 sizeof(out->search[0]), "%s", d->cfg.search[i]);
	for (i = 0; i < nlease_search && out->nsearch < UNET_MAX_SEARCH; i++) {
		int dup = 0, k;
		size_t sl;

		for (k = 0; k < out->nsearch; k++)
			if (!strcmp(out->search[k], lease_search[i]))
				dup = 1;
		if (!dup) {
			sl = strlen(lease_search[i]);
			if (sl >= sizeof(out->search[0]))
				sl = sizeof(out->search[0]) - 1;
			memcpy(out->search[out->nsearch], lease_search[i], sl);
			out->search[out->nsearch][sl] = '\0';
			out->nsearch++;
		}
	}
	if (d->cfg.ndns > 0) {
		out->ndns = d->cfg.ndns;
		memcpy(out->dns, d->cfg.dns, sizeof(out->dns));
	}
	if (ipv6_wants_static(d)) {
		out->has_address6 = d->cfg.has_address6;
		out->address6 = d->cfg.address6;
		out->prefixlen6 = d->cfg.prefixlen6;
		out->has_gateway6 = d->cfg.has_gateway6;
		out->gateway6 = d->cfg.gateway6;
	} else if (ipv6_wants_slaac(d)) {
		out->has_address6 = d->v6.has_address;
		out->address6 = d->v6.address;
		out->prefixlen6 = d->v6.prefixlen;
		out->has_gateway6 = d->v6.has_gateway;
		out->gateway6 = d->v6.gateway;
		/* RDNSS servers are learned DNS: skip them when netd.conf
		 * pins its own dns= entries (handled above). */
		if (d->cfg.ndns == 0)
			for (i = 0; i < d->v6.ndns && out->ndns < UNET_MAX_DNS; i++)
				out->dns[out->ndns++] = d->v6.dns[i];
		for (i = 0; i < d->v6.nsearch && out->nsearch < UNET_MAX_SEARCH; i++) {
			int dup = 0, k;

			for (k = 0; k < out->nsearch; k++)
				if (!strcmp(out->search[k], d->v6.search[i]))
					dup = 1;
			if (!dup)
				snprintf(out->search[out->nsearch++],
					 sizeof(out->search[0]), "%s", d->v6.search[i]);
		}
	}
}

/* Installs `cfg` on the current link and publishes DNS. */
static int apply(struct netd *d, const struct unet_netcfg *cfg)
{
	char a[INET6_ADDRSTRLEN], g[INET6_ADDRSTRLEN];
	int r;

	withdraw(d);
	if ((r = unet_nl_link_up(d->nl, d->link.index)) < 0)
		goto fail;
	if (cfg->has_address &&
	    (r = unet_nl_addr_add4(d->nl, d->link.index, cfg->address,
				   cfg->prefixlen)) < 0)
		goto fail;
	if (cfg->has_address6 &&
	    (r = unet_nl_addr_add6(d->nl, d->link.index, &cfg->address6,
				   cfg->prefixlen6)) < 0)
		goto fail;
	if (cfg->has_gateway &&
	    (r = unet_nl_route_default4(d->nl, d->link.index, 1, cfg->gateway,
					cfg->proto)) < 0)
		goto fail;
	if (cfg->has_gateway6 &&
	    (r = unet_nl_route_default6(d->nl, d->link.index, 1, &cfg->gateway6,
					cfg->proto)) < 0)
		goto fail;

	d->net = *cfg;
	write_upstream(d);
	write_resolv_conf(d);
	flush_resolver_cache(d);

	if (cfg->has_address) {
		inet_ntop(AF_INET, &cfg->address, a, sizeof(a));
		if (cfg->has_gateway) {
			inet_ntop(AF_INET, &cfg->gateway, g, sizeof(g));
			unet_log("%s: %s/%d via %s, %d DNS server(s)", d->link.name,
				 a, cfg->prefixlen, g, cfg->ndns);
		} else {
			unet_log("%s: %s/%d (no gateway), %d DNS server(s)",
				 d->link.name, a, cfg->prefixlen, cfg->ndns);
		}
	} else {
		unet_log("%s: IPv4 none, %d DNS server(s)", d->link.name, cfg->ndns);
	}
	if (cfg->has_address6) {
		inet_ntop(AF_INET6, &cfg->address6, a, sizeof(a));
		if (cfg->has_gateway6) {
			inet_ntop(AF_INET6, &cfg->gateway6, g, sizeof(g));
			unet_log("%s: %s/%d via %s (IPv6)", d->link.name, a,
				 cfg->prefixlen6, g);
		} else {
			unet_log("%s: %s/%d (IPv6, no gateway)", d->link.name, a,
				 cfg->prefixlen6);
		}
	}
	return 0;

fail:
	unet_log("cannot configure %s: %s", d->link.name, strerror(-r));
	withdraw(d);
	return r;
}

static void static_netcfg(const struct unet_config *c, struct unet_netcfg *out)
{
	memset(out, 0, sizeof(*out));
	out->has_address = c->has_address;
	out->address = c->address;
	out->prefixlen = c->prefixlen;
	out->has_gateway = c->has_gateway;
	out->gateway = c->gateway;
	out->ndns = c->ndns;
	memcpy(out->dns, c->dns, sizeof(c->dns));
	out->nsearch = c->nsearch;
	memcpy(out->search, c->search, sizeof(out->search));
	out->proto = RTPROT_STATIC;
}

/* Starts the lease clock after a successful DHCP acquisition or renewal. */
static void start_lease_clock(struct netd *d, uint32_t lease_s)
{
	int64_t now = unet_mono_ms();

	d->renew_at_ms = now + (int64_t)lease_s * 500;
	d->expire_ms = now + (int64_t)lease_s * 1000;
	d->retry_at_ms = 0;
	if (d->verbose)
		unet_log("lease %u s; renew in %lld s", lease_s,
			 (long long)(lease_s / 2));
}

static int same_addr4(const struct unet_netcfg *a, const struct unet_netcfg *b)
{
	if (a->has_address != b->has_address || a->has_gateway != b->has_gateway)
		return 0;
	if (a->has_address &&
	    (a->address.s_addr != b->address.s_addr ||
	     a->prefixlen != b->prefixlen))
		return 0;
	if (a->has_gateway && a->gateway.s_addr != b->gateway.s_addr)
		return 0;
	return 1;
}

static void do_acquire(struct netd *d)
{
	struct unet_netcfg net;
	uint32_t lease_s = 0;
	int r;

	if (d->cfg.method == UNET_METHOD_STATIC) {
		static_netcfg(&d->cfg, &net);
		d->dhcp_net = net;
		compose_netcfg(d, &net);
		if (apply(d, &net) == 0) {
			d->state = NETD_BOUND;
			d->renew_at_ms = d->expire_ms = 0;
		} else {
			d->retry_at_ms = unet_mono_ms() + NETD_RETRY_MS;
		}
		return;
	}

	r = unet_dhcp_acquire(&d->link, d->cfg.dhcp_timeout, &net, &lease_s);
	if (r == 0) {
		d->dhcp_net = net;
		compose_netcfg(d, &net);
		if (apply(d, &net) == 0) {
			start_lease_clock(d, lease_s);
			d->state = NETD_BOUND;
			return;
		}
		d->retry_at_ms = unet_mono_ms() + NETD_RETRY_MS;
		return;
	}
	unet_log("DHCP on %s failed: %s; retrying", d->link.name, strerror(-r));
	d->retry_at_ms = unet_mono_ms() + NETD_RETRY_MS;
}

static void do_renew(struct netd *d)
{
	struct unet_netcfg net;
	uint32_t lease_s = 0;
	int64_t now = unet_mono_ms();
	int r;

	if (d->cfg.method == UNET_METHOD_STATIC || now < d->renew_at_ms)
		return;

	r = unet_dhcp_renew(&d->link, &d->dhcp_net, d->cfg.dhcp_timeout, &net,
			    &lease_s);
	if (r == 0 && same_addr4(&net, &d->dhcp_net)) {
		int dns_changed = net.ndns != d->dhcp_net.ndns;
		int i;

		for (i = 0; !dns_changed && i < net.ndns; i++)
			if (net.dns[i].family != d->dhcp_net.dns[i].family ||
			    memcmp(&net.dns[i].addr.v4,
				   &d->dhcp_net.dns[i].addr.v4, 4) != 0)
				dns_changed = 1;
		d->dhcp_net = net;
		if (dns_changed) {
			compose_netcfg(d, &net);
			if (apply(d, &net) < 0) {
				d->state = NETD_ACQUIRE;
				return;
			}
		}
		start_lease_clock(d, lease_s);
		return;
	}
	if (r == 0) {
		unet_log("server moved %s to a new address; reconfiguring",
			 d->link.name);
		d->state = NETD_ACQUIRE;
		withdraw(d);
		return;
	}

	unet_log("lease renewal on %s failed: %s", d->link.name, strerror(-r));
	if (now >= d->expire_ms) {
		unet_log("lease expired on %s; restarting DHCP", d->link.name);
		d->state = NETD_ACQUIRE;
		withdraw(d);
		return;
	}
	/* Retry at a short interval until the lease expires. */
	d->renew_at_ms = now + NETD_RETRY_MS;
}

/* Polls RAs while BOUND and reapplies when the SLAAC configuration changes. */
static void do_slaac_poll(struct netd *d)
{
	struct unet_v6cfg v6;
	struct unet_netcfg net;
	int changed;

	if (!d->ra)
		return;
	changed = unet_ra_poll(d->ra, NETD_RA_POLL_MS, &v6);
	if (changed < 0) {
		if (d->verbose)
			unet_log("RA poll on %s failed: %s", d->link.name,
				 strerror(-changed));
		return;
	}
	if (!changed)
		return;
	d->v6 = v6;
	if (d->state != NETD_BOUND)
		return;
	compose_netcfg(d, &net);
	if (apply(d, &net) < 0)
		d->state = NETD_ACQUIRE;
}

static void ra_teardown(struct netd *d)
{
	if (d->ra) {
		unet_ra_close(d->ra);
		d->ra = NULL;
	}
	memset(&d->v6, 0, sizeof(d->v6));
}

static int ra_setup(struct netd *d)
{
	int r;

	ra_teardown(d);
	if (!ipv6_wants_slaac(d))
		return 0;
	r = unet_ipv6_disable_ra(d->link.name);
	if (r < 0 && d->verbose)
		unet_log("cannot disable kernel RA on %s: %s", d->link.name,
			 strerror(-r));
	r = unet_ra_open(d->link.index, d->link.mac, &d->ra);
	if (r < 0) {
		unet_log("cannot open RA socket on %s: %s; IPv6 unavailable",
			 d->link.name, strerror(-r));
		d->ra = NULL;
		return r;
	}
	unet_ra_send_rs(d->ra);
	return 0;
}

/* One iteration of the state machine. */
static void step(struct netd *d)
{
	int r;

	if (d->have_link) {
		r = refresh_link(d);
		if (r < 0) {
			unet_log("link %s disappeared", d->link.name);
			withdraw(d);
			ra_teardown(d);
			d->have_link = 0;
			d->state = NETD_WAIT_LINK;
			return;
		}
		if (d->state != NETD_WAIT_LINK && !carrier_up(&d->link)) {
			unet_log("carrier lost on %s", d->link.name);
			withdraw(d);
			ra_teardown(d);
			d->state = NETD_WAIT_LINK;
			return;
		}
	}

	switch (d->state) {
	case NETD_WAIT_LINK:
		if (!d->have_link) {
			r = select_link(d, &d->link);
			if (r < 0) {
				if (d->verbose)
					unet_log("no usable link yet");
				return;
			}
			d->have_link = 1;
			unet_log("selected link %s", d->link.name);
		}
		/* LOWER_UP (carrier) is only reported once the link is
		 * administratively up, so bring it up before checking carrier. */
		if (!(d->link.flags & IFF_UP)) {
			if ((r = unet_nl_link_up(d->nl, d->link.index)) < 0) {
				unet_log("cannot bring up %s: %s", d->link.name,
					 strerror(-r));
				return;
			}
			if ((r = refresh_link(d)) < 0)
				return;
		}
		if (!carrier_up(&d->link)) {
			if (d->verbose)
				unet_log("waiting for carrier on %s", d->link.name);
			return;
		}
		ra_setup(d);
		d->state = NETD_ACQUIRE;
		d->retry_at_ms = 0;
		return;

	case NETD_ACQUIRE:
		if (d->ra)
			do_slaac_poll(d);
		if (unet_mono_ms() < d->retry_at_ms)
			return;
		do_acquire(d);
		return;

	case NETD_BOUND:
		do_slaac_poll(d);
		do_renew(d);
		return;
	}
}

static int run(struct netd *d)
{
	unet_install_signal_handlers();

	if (unet_mkdirs(d->run_dir, 0755) < 0)
		unet_log("warning: cannot create %s", d->run_dir);
	/* A previous run's DNS list must not outlive that run's configuration. */
	unet_remove_file(d->upstream_path);

	if (unet_nl_open(&d->nl) < 0) {
		unet_log("cannot open netlink socket");
		return 1;
	}

	unet_log("started (method=%s, interface=%s, ipv6=%s)",
		 d->cfg.method == UNET_METHOD_DHCP ? "dhcp" : "static",
		 d->cfg.ifname, ipv6_mode_name(d->cfg.ipv6));

	while (!unet_stop_requested) {
		step(d);
		unet_sleep_ms(NETD_TICK_MS);
	}

	withdraw(d);
	ra_teardown(d);
	unet_nl_close(d->nl);
	unet_log("stopped");
	return 0;
}

int main(int argc, char **argv)
{
	struct netd d;
	char err[256] = "";
	int check = 0;
	int i, r;

	unet_prog = "uinit-netd";
	memset(&d, 0, sizeof(d));
	snprintf(d.root, sizeof(d.root), "/");
	d.state = NETD_WAIT_LINK;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
			usage(stdout);
			return 0;
		}
		if (!strcmp(argv[i], "--version")) {
			puts("uinit-netd " NETD_VERSION);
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
			return UNET_EX_USAGE;
		}
	}

	if (unet_join_path(d.upstream_path, sizeof(d.upstream_path), d.root,
			   UNET_UPSTREAM_REL) < 0 ||
	    unet_join_path(d.run_dir, sizeof(d.run_dir), d.root,
			   UNET_RUN_DIR_REL) < 0 ||
	    unet_join_path(d.resolv_path, sizeof(d.resolv_path), d.root,
			   UNET_RESOLV_REL) < 0 ||
	    unet_join_path(d.flush_path, sizeof(d.flush_path), d.root,
			   "run/network/cache-flush") < 0) {
		unet_log("root path too long");
		return UNET_EX_CONFIG;
	}

	r = load_config(&d, err, sizeof(err));
	if (r < 0) {
		unet_log("configuration error: %s", err[0] ? err : strerror(-r));
		return UNET_EX_CONFIG;
	}

	if (check) {
		print_config(&d.cfg);
		return 0;
	}

	return run(&d);
}
