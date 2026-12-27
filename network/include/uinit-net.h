/*
 * uinit-net.h - declarations shared by the Urados network services
 * (uinit-netd and uinit-resolved).
 *
 * Scope: IPv4 over one active Ethernet link at a time, DHCPv4 or static
 * configuration, and a loopback DNS forwarder. Paths are resolved below an
 * optional --root DIR so the services can be exercised without touching the
 * host; without --root they use the device layout.
 *
 * Build with -D_GNU_SOURCE (set by network/Makefile) for the Linux-specific
 * socket options used here.
 */
#ifndef UINIT_NET_H
#define UINIT_NET_H

#include <netinet/in.h>
#include <linux/if.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* Paths relative to the root (see unet_join_path). */
#define UNET_CONF_REL       "urados/etc/urados/network/netd.conf"
#define UNET_RUN_DIR_REL    "run/network"
/* Upstream DNS servers published by uinit-netd and read by uinit-resolved. */
#define UNET_UPSTREAM_REL   "run/network/upstream-dns.conf"

#define UNET_MAX_DNS        4
#define UNET_PATH_MAX       4096
#define UNET_CONF_MAX       16384
#define UNET_LEASE_MIN_S    60
#define UNET_LEASE_DEFAULT_S 3600

/* sysexits-style status codes. */
#define UNET_EX_USAGE       64
#define UNET_EX_CONFIG      78

enum unet_method {
	UNET_METHOD_DHCP = 0,
	UNET_METHOD_STATIC = 1
};

/* Parsed netd.conf. An empty ifname means "auto". */
struct unet_config {
	char ifname[IFNAMSIZ];
	enum unet_method method;
	int has_address;
	struct in_addr address;
	int prefixlen;
	int has_gateway;
	struct in_addr gateway;
	int ndns;
	struct in_addr dns[UNET_MAX_DNS];
	unsigned int dhcp_timeout;	/* seconds per DHCP attempt */
};

/* IPv4 configuration applied to one link (from static config or a lease). */
struct unet_netcfg {
	struct in_addr address;
	int prefixlen;
	int has_gateway;
	struct in_addr gateway;
	int ndns;
	struct in_addr dns[UNET_MAX_DNS];
	int has_server;			/* DHCP server identifier known */
	struct in_addr server_id;
	unsigned char proto;		/* rtnetlink protocol for the default route */
};

struct unet_link {
	int index;
	char name[IFNAMSIZ];
	unsigned short arphrd;
	unsigned int flags;
	unsigned char mac[6];
	int mac_len;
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
/* Reads up to size-1 bytes and NUL-terminates. Returns 0 or -errno
 * (-EFBIG when the file does not fit). */
int unet_read_file(const char *path, char *buf, size_t size, size_t *len);

/* conf.c */
void unet_config_defaults(struct unet_config *c);
int unet_config_load(const char *path, struct unet_config *c,
		     char *err, size_t errlen);
int unet_parse_ipv4(const char *s, struct in_addr *out);
int unet_parse_cidr(const char *s, struct in_addr *addr, int *prefixlen);
int unet_parse_resolv(const char *text, struct in_addr *dns, int max);

/* nl.c - rtnetlink helpers. Return 0 or a negative errno. */
struct unet_nl;
int unet_nl_open(struct unet_nl **out);
void unet_nl_close(struct unet_nl *nl);
int unet_nl_list_links(struct unet_nl *nl, struct unet_link *links, int max,
		       int *count);
int unet_nl_link_up(struct unet_nl *nl, int index);
int unet_nl_addr_flush4(struct unet_nl *nl, int index);
int unet_nl_addr_add4(struct unet_nl *nl, int index, struct in_addr addr,
		      int prefixlen);
int unet_nl_route_default4(struct unet_nl *nl, int index, int has_gw,
			   struct in_addr gw, unsigned char proto);
int unet_nl_route_default4_del(struct unet_nl *nl, int index);

/* dhcp.c - DHCPv4 client (DISCOVER/REQUEST over a device-bound UDP socket).
 * Returns 0 with the acquired configuration and lease length in seconds, or
 * a negative errno (-ETIMEDOUT when no server answered, -EACCES on NAK). */
int unet_dhcp_acquire(const struct unet_link *link, unsigned int timeout_s,
		      struct unet_netcfg *out, uint32_t *lease_s);

/* Renews the lease in `cur` with a unicast DHCPREQUEST to the server. Same
 * return convention as unet_dhcp_acquire; `cur` must carry the server id. */
int unet_dhcp_renew(const struct unet_link *link,
		    const struct unet_netcfg *cur, unsigned int timeout_s,
		    struct unet_netcfg *out, uint32_t *lease_s);

#endif /* UINIT_NET_H */
