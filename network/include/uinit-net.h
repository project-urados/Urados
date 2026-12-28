/*
 * uinit-net.h - declarations shared by the Urados network services
 * (uinit-netd and uinit-resolved).
 *
 * Scope: dual-stack IPv4 + IPv6 over one active Ethernet link at a time.
 * IPv4 comes from DHCPv4 (RFC 2131) or static configuration; IPv6 comes
 * from SLAAC (RFC 4861/4862 Router Advertisements with RDNSS, RFC 8106)
 * or static configuration. Paths are resolved below an optional --root
 * DIR so the services can be exercised without touching the host;
 * without --root they use the device layout.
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
#define UNET_CONF_REL       "data/system/etc/network/netd.conf"
#define UNET_RUN_DIR_REL    "run/network"
/* Upstream DNS servers published by uinit-netd and read by uinit-resolved. */
#define UNET_UPSTREAM_REL   "run/network/upstream-dns.conf"
/* resolv.conf published by uinit-netd for stub-resolver clients. */
#define UNET_RESOLV_REL     "etc/resolv.conf"

/* Storage for DNS server lists (all families combined). netd.conf accepts
 * at most UNET_MAX_CONF_DNS entries; runtime lists (DHCP + RDNSS) may use
 * the full storage. */
#define UNET_MAX_DNS        8
#define UNET_MAX_CONF_DNS   4
#define UNET_PATH_MAX       4096
#define UNET_CONF_MAX       16384
#define UNET_LEASE_MIN_S    60
#define UNET_LEASE_DEFAULT_S 3600
/* DNS search domains (DHCP option 119, RA DNSSL, static config). */
#define UNET_MAX_SEARCH     6
#define UNET_DOMAIN_MAX     254

/* sysexits-style status codes. */
#define UNET_EX_USAGE       64
#define UNET_EX_CONFIG      78

enum unet_method {
	UNET_METHOD_DHCP = 0,
	UNET_METHOD_STATIC = 1
};

/* How the IPv6 configuration is obtained. AUTO means SLAAC with DHCP and
 * no IPv6 with static IPv4 (unless address6 promotes it to STATIC). */
enum unet_ipv6_mode {
	UNET_IPV6_AUTO = 0,
	UNET_IPV6_OFF = 1,
	UNET_IPV6_SLAAC = 2,
	UNET_IPV6_STATIC = 3
};

/* One IP address of either family. `scope` holds an interface name for
 * scoped (link-local) IPv6 addresses, or is empty. */
struct unet_addr {
	int family;			/* AF_INET or AF_INET6 */
	union {
		struct in_addr v4;
		struct in6_addr v6;
	} addr;
	char scope[IFNAMSIZ];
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
	int has_address6;
	struct in6_addr address6;
	int prefixlen6;
	int has_gateway6;
	struct in6_addr gateway6;
	enum unet_ipv6_mode ipv6;
	int ndns;
	struct unet_addr dns[UNET_MAX_DNS];
	unsigned int dhcp_timeout;	/* seconds per DHCP attempt */
	int nsearch;
	char search[UNET_MAX_SEARCH][UNET_DOMAIN_MAX + 1];
};

/* Full configuration applied to one link (from static config, a DHCPv4
 * lease, and/or SLAAC). Either family may be absent (has_* clear). */
struct unet_netcfg {
	int has_address;
	struct in_addr address;
	int prefixlen;
	int has_gateway;
	struct in_addr gateway;
	int has_address6;
	struct in6_addr address6;
	int prefixlen6;
	int has_gateway6;
	struct in6_addr gateway6;
	int ndns;
	struct unet_addr dns[UNET_MAX_DNS];
	int has_server;			/* DHCP server identifier known */
	struct in_addr server_id;
	unsigned char proto;		/* rtnetlink protocol for the default routes */
	int nsearch;
	char search[UNET_MAX_SEARCH][UNET_DOMAIN_MAX + 1];
};

/* IPv6 configuration learned from Router Advertisements. */
struct unet_v6cfg {
	int has_address;
	struct in6_addr address;
	int prefixlen;
	int has_gateway;
	struct in6_addr gateway;
	int ndns;
	struct unet_addr dns[UNET_MAX_DNS];
	int nsearch;
	char search[UNET_MAX_SEARCH][UNET_DOMAIN_MAX + 1];
	int64_t expire_ms;		/* when the address stops being preferred */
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
int unet_parse_ipv6(const char *s, struct in6_addr *out);
/* Parses "a.b.c.d/len". The prefix length must be 0..32. */
int unet_parse_cidr(const char *s, struct in_addr *addr, int *prefixlen);
/* Parses "aaaa::bbbb/len". The prefix length must be 0..128. */
int unet_parse_cidr6(const char *s, struct in6_addr *addr, int *prefixlen);
/* Parses one IP address of either family, with an optional "%scope"
 * suffix for IPv6 link-local addresses. */
int unet_parse_ip(const char *s, struct unet_addr *out);
/* Formats an address without scope. Returns buf. */
char *unet_addr_to_str(const struct unet_addr *a, char *buf, size_t size);
int unet_parse_resolv(const char *text, struct unet_addr *dns, int max);
/* Validates a DNS domain name (labels of letters/digits/hyphen). */
int unet_valid_domain(const char *s);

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
int unet_nl_addr_add6(struct unet_nl *nl, int index,
		      const struct in6_addr *addr, int prefixlen);
int unet_nl_addr_del6(struct unet_nl *nl, int index,
		      const struct in6_addr *addr, int prefixlen);
int unet_nl_route_default6(struct unet_nl *nl, int index, int has_gw,
			   const struct in6_addr *gw, unsigned char proto);
int unet_nl_route_default6_del(struct unet_nl *nl, int index);

/* dhcp.c - DHCPv4 client (DISCOVER/REQUEST). Replies are received on an
 * AF_PACKET socket bound to the link so strict reverse-path filtering
 * (rp_filter) cannot drop an OFFER before the link has an address; the
 * UDP socket bound with SO_BINDTODEVICE is used for transmitting and as
 * a receive fallback where AF_PACKET is unavailable. Returns 0 with the
 * acquired configuration and lease length in seconds, or a negative
 * errno (-ETIMEDOUT when no server answered, -EACCES on NAK). */
int unet_dhcp_acquire(const struct unet_link *link, unsigned int timeout_s,
		      struct unet_netcfg *out, uint32_t *lease_s);

/* Renews the lease in `cur` with a unicast DHCPREQUEST to the server. Same
 * return convention as unet_dhcp_acquire; `cur` must carry the server id. */
int unet_dhcp_renew(const struct unet_link *link,
		    const struct unet_netcfg *cur, unsigned int timeout_s,
		    struct unet_netcfg *out, uint32_t *lease_s);

/* ipv6.c - SLAAC via Router Advertisements received on an AF_PACKET
 * socket (also immune to reverse-path filtering, and independent of the
 * kernel's own RA handling, which netd disables per link). One router
 * is tracked: the first valid RA source wins until its lifetime ends. */
struct unet_ra;
int unet_ra_open(int ifindex, const unsigned char mac[6],
		 struct unet_ra **out);
void unet_ra_close(struct unet_ra *ra);
int unet_ra_ifindex(const struct unet_ra *ra);
/* Sends a Router Solicitation on the link. Returns 0 or -errno. */
int unet_ra_send_rs(struct unet_ra *ra);
/* Waits up to timeout_ms for RAs, applies expirations, and copies the
 * current configuration to *out (zeroed when none is valid). Returns 1
 * when the configuration changed, 0 when unchanged, or -errno. */
int unet_ra_poll(struct unet_ra *ra, int timeout_ms, struct unet_v6cfg *out);
/* Sets accept_ra=0 for `ifname` in the (real, non-rooted) sysctl tree so
 * the kernel does not install its own SLAAC addresses/routes alongside
 * the ones netd manages. Returns 0 or -errno. */
int unet_ipv6_disable_ra(const char *ifname);

#endif /* UINIT_NET_H */
