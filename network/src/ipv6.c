/*
 * ipv6.c - SLAAC (RFC 4861/4862) for a single Ethernet link, with RDNSS
 * (RFC 8106) DNS discovery.
 *
 * Router Advertisements are received on an AF_PACKET socket bound to the
 * link, so no kernel IPv6 address needs to exist first and the IPv4-style
 * reverse-path problem does not arise. netd disables the kernel's own RA
 * handling on the link (accept_ra=0) so exactly one agent installs IPv6
 * addresses, routes, and DNS servers. Router Solicitations are sent on
 * open and periodically until a valid RA arrives.
 *
 * One router is tracked at a time: the first valid RA source wins until
 * its router lifetime expires; competing RAs are ignored. From that RA the
 * module derives at most one SLAAC address (the first autonomous prefix
 * with a usable preferred lifetime, combined with the link MAC via the
 * modified EUI-64), the default route via the router, and any RDNSS
 * servers. Lifetimes are tracked in preferred-lifetime terms: when the
 * preferred lifetime lapses the configuration is withdrawn (deprecated
 * addresses are not kept).
 */
#include "uinit-net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/ipv6.h>
#include <netinet/in.h>
#include <netinet/ip6.h>
#include <netinet/icmp6.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define IPV6_MULTICAST_RS   0xff02
#define IPV6_MULTICAST_RA   0xff02
#define ND_OPT_PREFIX       3
#define ND_OPT_RDNSS        25
#define ND_OPT_DNSSL        31
#define RA_MIN_LEN          16	/* sizeof(struct nd_router_advert) */
#define RS_SEND_INTERVAL_MS 4000
#define RA_MAX_AGE_MS       1800000	/* poll cap: notice expiry within 30 min */

struct unet_ra {
	int fd;
	int ifindex;
	unsigned char mac[6];
	int64_t last_rs_ms;
	int have_router;
	struct in6_addr router;
	int64_t router_expire_ms;
	int64_t cfg_expire_ms;	/* preferred lifetime of the current address */
	struct unet_v6cfg cfg;
};

static uint32_t be32(const unsigned char *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | p[3];
}

static uint16_t be16(const unsigned char *p)
{
	return (uint16_t)((p[0] << 8) | p[1]);
}

/* RFC 4862 modified EUI-64 from a 48-bit MAC. */
static void eui64(const unsigned char mac[6], struct in6_addr *out)
{
	out->s6_addr[8] = (unsigned char)(mac[0] ^ 0x02);
	out->s6_addr[9] = mac[1];
	out->s6_addr[10] = mac[2];
	out->s6_addr[11] = 0xff;
	out->s6_addr[12] = 0xfe;
	out->s6_addr[13] = mac[3];
	out->s6_addr[14] = mac[4];
	out->s6_addr[15] = mac[5];
}

/* Sums a 16-bit one's-complement checksum over `len` bytes at `p`. */
static uint32_t csum_add(uint32_t sum, const unsigned char *p, size_t len)
{
	while (len > 1) {
		sum += (uint32_t)((p[0] << 8) | p[1]);
		p += 2;
		len -= 2;
	}
	if (len)
		sum += (uint32_t)(p[0] << 8);
	return sum;
}

static uint16_t csum_fold(uint32_t sum)
{
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return (uint16_t)~sum;
}

/* Pseudo-header checksum for an ICMPv6 message src -> dst. */
static uint16_t icmp6_checksum(const struct in6_addr *src,
			       const struct in6_addr *dst,
			       const unsigned char *msg, size_t len)
{
	uint32_t sum = 0;

	sum = csum_add(sum, src->s6_addr, 16);
	sum = csum_add(sum, dst->s6_addr, 16);
	sum += (uint32_t)(len >> 16);
	sum += (uint32_t)(len & 0xffff);
	sum += 0;	/* zero bytes: next-header (ICMPv6) */
	sum += IPPROTO_ICMPV6;
	sum = csum_add(sum, msg, len);
	return csum_fold(sum);
}

int unet_ra_open(int ifindex, const unsigned char mac[6], struct unet_ra **out)
{
	struct sockaddr_ll sll;
	struct unet_ra *ra;
	int fd;

	fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(ETH_P_IPV6));
	if (fd < 0)
		return -errno;
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_IPV6);
	sll.sll_ifindex = ifindex;
	if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
		int e = -errno;

		close(fd);
		return e;
	}
	ra = calloc(1, sizeof(*ra));
	if (!ra) {
		close(fd);
		return -ENOMEM;
	}
	ra->fd = fd;
	ra->ifindex = ifindex;
	memcpy(ra->mac, mac, 6);
	ra->last_rs_ms = 0;
	*out = ra;
	return 0;
}

void unet_ra_close(struct unet_ra *ra)
{
	if (!ra)
		return;
	close(ra->fd);
	free(ra);
}

int unet_ra_ifindex(const struct unet_ra *ra)
{
	return ra->ifindex;
}

int unet_ra_send_rs(struct unet_ra *ra)
{
	unsigned char frame[14 + sizeof(struct ip6_hdr) +
			    sizeof(struct nd_router_solicit)];
	struct ethhdr *eth = (struct ethhdr *)frame;
	struct ip6_hdr *ip6 = (struct ip6_hdr *)(frame + 14);
	struct nd_router_solicit *rs =
		(struct nd_router_solicit *)(frame + 14 + sizeof(*ip6));
	struct in6_addr dst;
	struct sockaddr_ll sll;
	size_t len = sizeof(frame);
	uint16_t csum;

	memset(frame, 0, sizeof(frame));
	memset(eth->h_dest, 0xff, 6);
	memcpy(eth->h_source, ra->mac, 6);
	eth->h_proto = htons(ETH_P_IPV6);

	/* Source: link-local formed from the MAC (no DAD; on a point-to-point
	 * style wired link this is what dhclient/systemd-networkd style
	 * clients effectively rely on, and a conflicted address would simply
	 * not be usable until the next RA refresh). */
	memset(&ip6->ip6_src, 0, sizeof(ip6->ip6_src));
	ip6->ip6_src.s6_addr[0] = 0xfe;
	ip6->ip6_src.s6_addr[1] = 0x80;
	eui64(ra->mac, &ip6->ip6_src);
	memset(&dst, 0, sizeof(dst));
	dst.s6_addr[0] = 0xff;
	dst.s6_addr[1] = 0x02;
	dst.s6_addr[15] = 0x02;	/* ff02::2 all-routers */
	ip6->ip6_dst = dst;
	ip6->ip6_nxt = IPPROTO_ICMPV6;
	ip6->ip6_hops = 64;
	ip6->ip6_plen = htons(sizeof(*rs));

	memset(rs, 0, sizeof(*rs));
	rs->nd_rs_type = ND_ROUTER_SOLICIT;
	csum = icmp6_checksum(&ip6->ip6_src, &ip6->ip6_dst,
			      (const unsigned char *)rs, sizeof(*rs));
	rs->nd_rs_cksum = htons(csum);

	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_IPV6);
	sll.sll_ifindex = ra->ifindex;
	sll.sll_halen = 6;
	memcpy(sll.sll_addr, eth->h_dest, 6);
	if (sendto(ra->fd, frame, len, 0, (struct sockaddr *)&sll,
		   sizeof(sll)) < 0)
		return -errno;
	ra->last_rs_ms = unet_mono_ms();
	return 0;
}

static void ra_clear(struct unet_ra *ra)
{
	memset(&ra->cfg, 0, sizeof(ra->cfg));
	ra->have_router = 0;
	memset(&ra->router, 0, sizeof(ra->router));
	ra->router_expire_ms = 0;
	ra->cfg_expire_ms = 0;
}

/* Applies expirations. Returns 1 when the configuration changed. */
static int ra_expire(struct unet_ra *ra)
{
	int64_t now = unet_mono_ms();

	if (!ra->have_router)
		return 0;
	if (ra->router_expire_ms <= now || ra->cfg_expire_ms <= now) {
		ra_clear(ra);
		return 1;
	}
	return 0;
}

static int same_v6cfg(const struct unet_v6cfg *a, const struct unet_v6cfg *b)
{
	int i;

	if (a->has_address != b->has_address || a->has_gateway != b->has_gateway ||
	    a->ndns != b->ndns)
		return 0;
	if (a->has_address &&
	    (memcmp(&a->address, &b->address, 16) != 0 ||
	     a->prefixlen != b->prefixlen))
		return 0;
	if (a->has_gateway && memcmp(&a->gateway, &b->gateway, 16) != 0)
		return 0;
	for (i = 0; i < a->ndns; i++) {
		if (a->dns[i].family != b->dns[i].family ||
		    memcmp(&a->dns[i].addr.v6, &b->dns[i].addr.v6, 16) != 0)
			return 0;
	}
	return 1;
}

/*
 * Parses one Router Advertisement payload (starting at the ICMPv6 header).
 * Returns 1 when accepted (and state refreshed), 0 when ignored.
 */
static int ra_handle(struct unet_ra *ra, const struct in6_addr *src,
		     const unsigned char *msg, size_t len)
{
	struct unet_v6cfg cfg;
	uint32_t router_life;
	int64_t now = unet_mono_ms();
	int64_t addr_expire = 0;
	size_t off;

	if (len < RA_MIN_LEN || msg[0] != ND_ROUTER_ADVERT)
		return 0;
	if (src->s6_addr[0] != 0xfe || (src->s6_addr[1] & 0xc0) != 0x80)
		return 0;	/* router source must be link-local (RFC 4861) */
	if (ra->have_router && memcmp(src, &ra->router, 16) != 0)
		return 0;	/* a different router is already tracked */
	router_life = be16(msg + 4);
	if (router_life == 0) {
		if (ra->have_router)
			ra_clear(ra);
		return 1;
	}

	memset(&cfg, 0, sizeof(cfg));
	cfg.has_gateway = 1;
	cfg.gateway = *src;

	off = RA_MIN_LEN;
	while (off + 2 <= len) {
		uint8_t type = msg[off];
		uint8_t units = msg[off + 1];
		size_t olen = (size_t)units * 8;

		if (units == 0 || off + olen > len)
			break;
		if (type == ND_OPT_PREFIX && olen >= 32 && !cfg.has_address) {
			/* ND_OPT_PREFIX (RFC 4861 4.3): type, len, prefix length,
			 * flags, valid lifetime, preferred lifetime, reserved,
			 * prefix. Offsets below are from the option start. */
			uint8_t plen = msg[off + 2];
			uint8_t flags = msg[off + 3];
			uint32_t valid = be32(msg + off + 4);
			uint32_t pref = be32(msg + off + 8);

			/* Autonomous flag, usable preferred lifetime, sane prefix. */
			if ((flags & 0x40) && pref > 0 && pref != 0xffffffffu &&
			    plen >= 1 && plen <= 64) {
				struct in6_addr iid;
				int i;

				eui64(ra->mac, &iid);
				memset(&cfg.address, 0, sizeof(cfg.address));
				memcpy(cfg.address.s6_addr, msg + off + 16,
				       (size_t)plen / 8);
				for (i = (plen / 8) * 8; i < 128; i += 8)
					cfg.address.s6_addr[i / 8] |=
						iid.s6_addr[i / 8];
				cfg.has_address = 1;
				cfg.prefixlen = plen;
				addr_expire = now + (int64_t)pref * 1000;
				(void)valid;
			}
		} else if (type == ND_OPT_RDNSS && olen >= 24) {
			/* RFC 8106: type, length, reserved(2), lifetime, addresses. */
			uint32_t life = be32(msg + off + 4);
			size_t k;

			if (life > 0) {
				for (k = 8; k + 16 <= olen &&
				     cfg.ndns < UNET_MAX_DNS; k += 16) {
					struct unet_addr *a = &cfg.dns[cfg.ndns++];

					memset(a, 0, sizeof(*a));
					a->family = AF_INET6;
					memcpy(&a->addr.v6, msg + off + k, 16);
				}
			}
		} else if (type == ND_OPT_DNSSL && olen >= 16) {
			/* RFC 8106 DNSSL: type, length, reserved(2), lifetime,
			 * then one or more uncompressed domain names. */
			uint32_t life = be32(msg + off + 4);
			size_t pos = off + 8, end = off + olen;

			if (life > 0) {
				while (pos < end && msg[pos] != 0 &&
				       cfg.nsearch < UNET_MAX_SEARCH) {
					char name[UNET_DOMAIN_MAX + 1];
					size_t o = 0;
					int bad = 0;

					while (pos < end && msg[pos] != 0) {
						unsigned char lab = msg[pos++];

						if (lab > 63 || pos + lab > end) {
							bad = 1;
							break;
						}
						if (o) {
							if (o + 1 >= sizeof(name)) {
								bad = 1;
								break;
							}
							name[o++] = '.';
						}
						if (o + lab >= sizeof(name)) {
							bad = 1;
							break;
						}
						memcpy(name + o, msg + pos, lab);
						o += lab;
						pos += lab;
					}
					if (pos < end && msg[pos] == 0)
						pos++;
					if (bad || o == 0)
						break;
					name[o] = '\0';
					if (unet_valid_domain(name) == 0)
						snprintf(cfg.search[cfg.nsearch++],
							 sizeof(cfg.search[0]), "%s", name);
				}
			}
		}
		off += olen;
	}

	ra->have_router = 1;
	ra->router = *src;
	ra->router_expire_ms = now + (int64_t)router_life * 1000;
	/* The address lives no longer than the shorter of its preferred
	 * lifetime and the router lifetime. Without an address the entry is
	 * bounded by the router lifetime alone. */
	ra->cfg_expire_ms = cfg.has_address && addr_expire > 0 &&
				    addr_expire < ra->router_expire_ms
				? addr_expire
				: ra->router_expire_ms;
	cfg.expire_ms = ra->cfg_expire_ms;
	ra->cfg = cfg;
	return 1;
}

/* Extracts and handles one Ethernet/IPv6/ICMPv6 RA frame. Returns 1 when
 * the frame was an RA (accepted or not), 0 otherwise. */
static int ra_handle_frame(struct unet_ra *ra, const unsigned char *frame,
			   size_t flen)
{
	size_t off = 14;
	uint16_t etype;
	const struct ip6_hdr *ip6;
	size_t payload_len;

	if (flen < off + 2)
		return 0;
	etype = (uint16_t)((frame[12] << 8) | frame[13]);
	if (etype == ETH_P_8021Q || etype == ETH_P_8021AD) {
		if (flen < off + 6)
			return 0;
		etype = (uint16_t)((frame[16] << 8) | frame[17]);
		off += 4;
	}
	if (etype != ETH_P_IPV6)
		return 0;
	if (flen < off + sizeof(*ip6))
		return 0;
	ip6 = (const struct ip6_hdr *)(frame + off);
	if (ip6->ip6_nxt != IPPROTO_ICMPV6)
		return 0;
	payload_len = ntohs(ip6->ip6_plen);
	if (payload_len == 0 || off + sizeof(*ip6) + payload_len > flen)
		return 0;
	ra_handle(ra, &ip6->ip6_src, frame + off + sizeof(*ip6), payload_len);
	return 1;
}

int unet_ra_poll(struct unet_ra *ra, int timeout_ms, struct unet_v6cfg *out)
{
	unsigned char frame[1600];
	struct unet_v6cfg before = ra->cfg;
	int changed = 0;
	int64_t deadline = unet_mono_ms() + timeout_ms;

	/* Periodic RS until a router answers, then refresh on expiry approach. */
	if (!ra->have_router &&
	    unet_mono_ms() - ra->last_rs_ms >= RS_SEND_INTERVAL_MS)
		unet_ra_send_rs(ra);

	while (unet_mono_ms() < deadline) {
		int64_t left = deadline - unet_mono_ms();
		struct pollfd pfd = { .fd = ra->fd, .events = POLLIN };
		int pr;

		if (unet_stop_requested)
			break;
		pr = poll(&pfd, 1, (int)(left > 1000 ? 1000 : left));
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (pr == 0)
			break;
		if (!(pfd.revents & POLLIN))
			continue;
		ssize_t n = recv(ra->fd, frame, sizeof(frame), 0);

		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return -errno;
		}
		ra_handle_frame(ra, frame, (size_t)n);
		/* One RA per poll is enough; netd reapplies and polls again. */
		break;
	}

	if (ra_expire(ra))
		changed = 1;
	if (!same_v6cfg(&before, &ra->cfg))
		changed = 1;
	*out = ra->cfg;
	return changed;
}

int unet_ipv6_disable_ra(const char *ifname)
{
	char path[512];
	char buf[8];
	int fd, r = 0;

	if (snprintf(path, sizeof(path),
		     "/proc/sys/net/ipv6/conf/%s/accept_ra", ifname) >=
	    (int)sizeof(path))
		return -ENAMETOOLONG;
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	if (write(fd, "0", 1) < 0)
		r = -errno;
	(void)buf;
	close(fd);
	return r;
}
