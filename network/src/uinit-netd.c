/*
 * uinit-netd - Urados network manager (IPv4, wired Ethernet only).
 *
 * Lifecycle, run in the foreground so Uinit can supervise it:
 *
 *   1. Read netd.conf (optional; defaults to DHCP on an auto-selected link).
 *   2. Pick the link: the configured name, or the first non-loopback Ethernet
 *      link with a MAC address when set to "auto".
 *   3. Wait for carrier, bring the link up, and obtain IPv4 configuration
 *      from static settings or a DHCPv4 lease.
 *   4. Install the address and default route, and publish the upstream DNS
 *      servers to run/network/upstream-dns.conf for uinit-resolved.
 *   5. Renew DHCP leases at T1. Lost carrier or a lapsed lease withdraws the
 *      configuration and returns to step 3.
 *   6. On SIGTERM/SIGINT, withdraw the configuration and exit 0.
 *
 * Wireless, IPv6, and resolv.conf updates are out of scope.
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

#define NETD_VERSION        "0.2.0"
#define NETD_MAX_LINKS      32
#define NETD_RETRY_MS       5000
#define NETD_TICK_MS        1000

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

	/* Current link and applied configuration. */
	struct unet_link link;
	int have_link;
	struct unet_netcfg net;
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

static void print_config(const struct unet_config *c)
{
	char a[INET_ADDRSTRLEN], g[INET_ADDRSTRLEN], buf[INET_ADDRSTRLEN];
	int i;

	printf("interface: %s\n", c->ifname);
	printf("method: %s\n", c->method == UNET_METHOD_DHCP ? "dhcp" : "static");
	if (c->has_address) {
		inet_ntop(AF_INET, &c->address, a, sizeof(a));
		printf("address: %s/%d\n", a, c->prefixlen);
	}
	if (c->has_gateway) {
		inet_ntop(AF_INET, &c->gateway, g, sizeof(g));
		printf("gateway: %s\n", g);
	}
	for (i = 0; i < c->ndns; i++) {
		inet_ntop(AF_INET, &c->dns[i], buf, sizeof(buf));
		printf("dns: %s\n", buf);
	}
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

static void write_upstream(struct netd *d)
{
	char text[UNET_CONF_MAX];
	size_t off = 0;
	int i;

	text[0] = '\0';
	for (i = 0; i < d->net.ndns; i++) {
		char a[INET_ADDRSTRLEN];

		inet_ntop(AF_INET, &d->net.dns[i], a, sizeof(a));
		off += (size_t)snprintf(text + off, sizeof(text) - off,
					"nameserver %s\n", a);
	}
	if (unet_write_file_atomic(d->upstream_path, text, off, 0644) < 0)
		unet_log("warning: cannot write %s", d->upstream_path);
}

/* Withdraws published DNS and removes the address and default route. */
static void withdraw(struct netd *d)
{
	int had_config = d->net.address.s_addr != 0;

	if (!d->have_link)
		return;
	unet_remove_file(d->upstream_path);
	unet_nl_route_default4_del(d->nl, d->link.index);
	unet_nl_addr_flush4(d->nl, d->link.index);
	if (had_config)
		unet_log("configuration withdrawn from %s", d->link.name);
	memset(&d->net, 0, sizeof(d->net));
}

/* Installs `cfg` on the current link and publishes DNS. */
static int apply(struct netd *d, const struct unet_netcfg *cfg)
{
	char a[INET_ADDRSTRLEN], g[INET_ADDRSTRLEN];
	int r;

	withdraw(d);
	if ((r = unet_nl_link_up(d->nl, d->link.index)) < 0)
		goto fail;
	if ((r = unet_nl_addr_add4(d->nl, d->link.index, cfg->address,
				   cfg->prefixlen)) < 0)
		goto fail;
	if (cfg->has_gateway &&
	    (r = unet_nl_route_default4(d->nl, d->link.index, 1, cfg->gateway,
					cfg->proto)) < 0)
		goto fail;

	d->net = *cfg;
	write_upstream(d);

	inet_ntop(AF_INET, &cfg->address, a, sizeof(a));
	if (cfg->has_gateway) {
		inet_ntop(AF_INET, &cfg->gateway, g, sizeof(g));
		unet_log("%s: %s/%d via %s, %d DNS server(s)", d->link.name, a,
			 cfg->prefixlen, g, cfg->ndns);
	} else {
		unet_log("%s: %s/%d (no gateway), %d DNS server(s)", d->link.name,
			 a, cfg->prefixlen, cfg->ndns);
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
	out->address = c->address;
	out->prefixlen = c->prefixlen;
	out->has_gateway = c->has_gateway;
	out->gateway = c->gateway;
	out->ndns = c->ndns;
	memcpy(out->dns, c->dns, sizeof(c->dns));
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

static void do_acquire(struct netd *d)
{
	struct unet_netcfg net;
	uint32_t lease_s = 0;
	int r;

	if (d->cfg.method == UNET_METHOD_STATIC) {
		static_netcfg(&d->cfg, &net);
		if (apply(d, &net) == 0) {
			d->state = NETD_BOUND;
			d->renew_at_ms = d->expire_ms = 0;
		} else {
			d->retry_at_ms = unet_mono_ms() + NETD_RETRY_MS;
		}
		return;
	}

	r = unet_dhcp_acquire(&d->link, d->cfg.dhcp_timeout, &net, &lease_s);
	if (r == 0 && apply(d, &net) == 0) {
		start_lease_clock(d, lease_s);
		d->state = NETD_BOUND;
		return;
	}
	if (r < 0)
		unet_log("DHCP on %s failed: %s; retrying", d->link.name,
			 strerror(-r));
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

	r = unet_dhcp_renew(&d->link, &d->net, d->cfg.dhcp_timeout, &net,
			    &lease_s);
	if (r == 0 && net.address.s_addr == d->net.address.s_addr) {
		if (net.has_gateway == d->net.has_gateway &&
		    (!net.has_gateway ||
		     net.gateway.s_addr == d->net.gateway.s_addr)) {
			/* Same address and route: refresh DNS and the lease clock
			 * without touching the link. */
			d->net = net;
			write_upstream(d);
		} else {
			/* The route changed: reapply the whole configuration. */
			if (apply(d, &net) < 0) {
				d->state = NETD_ACQUIRE;
				return;
			}
		}
		start_lease_clock(d, lease_s);
		return;
	}
	if (r == 0 && net.address.s_addr != d->net.address.s_addr) {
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

/* One iteration of the state machine. */
static void step(struct netd *d)
{
	int r;

	if (d->have_link) {
		r = refresh_link(d);
		if (r < 0) {
			unet_log("link %s disappeared", d->link.name);
			withdraw(d);
			d->have_link = 0;
			d->state = NETD_WAIT_LINK;
			return;
		}
		if (d->state != NETD_WAIT_LINK && !carrier_up(&d->link)) {
			unet_log("carrier lost on %s", d->link.name);
			withdraw(d);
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
		d->state = NETD_ACQUIRE;
		d->retry_at_ms = 0;
		return;

	case NETD_ACQUIRE:
		if (unet_mono_ms() < d->retry_at_ms)
			return;
		do_acquire(d);
		return;

	case NETD_BOUND:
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

	unet_log("started (method=%s, interface=%s)",
		 d->cfg.method == UNET_METHOD_DHCP ? "dhcp" : "static",
		 d->cfg.ifname);

	while (!unet_stop_requested) {
		step(d);
		unet_sleep_ms(NETD_TICK_MS);
	}

	withdraw(d);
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
			   UNET_RUN_DIR_REL) < 0) {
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
