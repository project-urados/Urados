/*
 * dhcp.c - minimal DHCPv4 client (RFC 2131/2132) for a single Ethernet link.
 *
 * Transmitting uses a UDP socket pinned to the link with SO_BINDTODEVICE.
 * Receiving uses an AF_PACKET socket bound to the link, which the kernel
 * delivers frames to before the IPv4 reverse-path filter (rp_filter) runs.
 * With strict filtering (rp_filter=2) a plain UDP socket would drop an
 * OFFER from a server on the link before the client has any address, because
 * no route back to the server exists yet; AF_PACKET (as used by dhclient)
 * avoids the check entirely. Where AF_PACKET is unavailable (for example a
 * sandbox without CAP_NET_RAW) the client falls back to receiving on the
 * UDP socket.
 *
 * Supports the DORA exchange (DISCOVER, OFFER, REQUEST, ACK) and unicast
 * renewal. Does not implement DHCP INFORM, DECLINE, rebinding, or
 * client-side ARP conflict checks.
 */
#include "uinit-net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/udp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#define DHCP_SERVER_PORT    67
#define DHCP_CLIENT_PORT    68
#define DHCP_MSG_MAX        1500
#define DHCP_FIXED_LEN      236
#define DHCP_OPTS_OFF       240
#define DHCP_MAGIC          0x63825363u
#define DHCP_FLAG_BROADCAST 0x8000
#define DHCP_RESEND_MS      2000

#define DHCP_BOOTREQUEST    1
#define DHCP_BOOTREPLY      2

#define DHCPDISCOVER        1
#define DHCPOFFER           2
#define DHCPREQUEST         3
#define DHCPACK             5
#define DHCPNAK             6

#define OPT_PAD             0
#define OPT_SUBNET          1
#define OPT_ROUTER          3
#define OPT_DNS             6
#define OPT_REQ_IP          50
#define OPT_LEASE           51
#define OPT_MSGTYPE         53
#define OPT_SERVER_ID       54
#define OPT_PARAM_REQ       55
#define OPT_T1              58
#define OPT_T2              59
#define OPT_CLIENT_ID       61
#define OPT_DOMAIN_SEARCH   119
#define OPT_DOMAIN_NAME     15
#define OPT_END             255

#ifndef RTPROT_DHCP
#define RTPROT_DHCP         16
#endif

struct dhcp_reply {
	int type;
	uint32_t xid;
	struct in_addr yiaddr;
	int has_mask;
	int prefixlen;
	int has_gateway;
	struct in_addr gateway;
	int ndns;
	struct unet_addr dns[UNET_MAX_DNS];
	int has_lease;
	uint32_t lease;
	int has_t1;
	uint32_t t1;
	int has_server;
	struct in_addr server_id;
	int nsearch;
	char search[UNET_MAX_SEARCH][UNET_DOMAIN_MAX + 1];
};

struct dhcp_client {
	int udp_fd;		/* transmit (and fallback receive) */
	int pkt_fd;		/* AF_PACKET receive, or -1 */
	unsigned char mac[6];
};

static void put_u32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)(v >> 24);
	p[1] = (unsigned char)(v >> 16);
	p[2] = (unsigned char)(v >> 8);
	p[3] = (unsigned char)v;
}

static int put_opt(unsigned char *buf, size_t size, size_t *off, uint8_t code,
		   const void *data, uint8_t len)
{
	if (*off + 2 + len > size)
		return -EMSGSIZE;
	buf[(*off)++] = code;
	buf[(*off)++] = len;
	if (len)
		memcpy(buf + *off, data, len);
	*off += len;
	return 0;
}

/*
 * Builds a client message. `ciaddr` is set only for renewal. `req_ip` and
 * `server` are included only in the SELECTING/INIT-REBOOT form of REQUEST.
 */
static int build_msg(unsigned char *buf, size_t size, const struct unet_link *link,
		     uint32_t xid, int type, struct in_addr ciaddr,
		     const struct in_addr *req_ip, const struct in_addr *server,
		     size_t *out_len)
{
	static const unsigned char params[] = { OPT_SUBNET, OPT_ROUTER, OPT_DNS,
						OPT_LEASE, OPT_T1, OPT_T2,
						OPT_DOMAIN_SEARCH, OPT_DOMAIN_NAME };
	unsigned char client_id[7];
	uint8_t t = (uint8_t)type;
	size_t off = DHCP_FIXED_LEN;
	int r;

	if (size < DHCP_OPTS_OFF + 1 || link->mac_len != 6)
		return -EINVAL;

	memset(buf, 0, size);
	buf[0] = DHCP_BOOTREQUEST;
	buf[1] = 1;		/* htype: Ethernet */
	buf[2] = 6;		/* hlen */
	put_u32(buf + 4, xid);
	buf[10] = DHCP_FLAG_BROADCAST >> 8;	/* flags: ask for broadcast replies */
	memcpy(buf + 12, &ciaddr, 4);
	memcpy(buf + 28, link->mac, 6);
	put_u32(buf + DHCP_FIXED_LEN, DHCP_MAGIC);

	off = DHCP_OPTS_OFF;
	client_id[0] = 1;
	memcpy(client_id + 1, link->mac, 6);

	if ((r = put_opt(buf, size, &off, OPT_MSGTYPE, &t, 1)) < 0 ||
	    (r = put_opt(buf, size, &off, OPT_CLIENT_ID, client_id, 7)) < 0)
		return r;
	if (req_ip && (r = put_opt(buf, size, &off, OPT_REQ_IP, req_ip, 4)) < 0)
		return r;
	if (server && (r = put_opt(buf, size, &off, OPT_SERVER_ID, server, 4)) < 0)
		return r;
	if ((r = put_opt(buf, size, &off, OPT_PARAM_REQ, params, sizeof(params))) < 0)
		return r;
	if (off >= size)
		return -EMSGSIZE;
	buf[off++] = OPT_END;
	*out_len = off;
	return 0;
}

static int open_udp_socket(const struct unet_link *link)
{
	struct sockaddr_in sa;
	int one = 1;
	int fd;

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;
	if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0 ||
	    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one)) < 0 ||
	    setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, link->name,
		       strlen(link->name) + 1) < 0) {
		int e = -errno;

		close(fd);
		return e;
	}

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(DHCP_CLIENT_PORT);
	sa.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		int e = -errno;

		close(fd);
		return e;
	}
	return fd;
}

/*
 * Opens the AF_PACKET receive socket. Returns -1 when packet sockets are
 * unavailable; the caller then receives on the UDP socket instead.
 */
static int open_packet_socket(const struct unet_link *link)
{
	struct sockaddr_ll sll;
	int fd;

	fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(ETH_P_IP));
	if (fd < 0)
		return -1;
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_IP);
	sll.sll_ifindex = link->index;
	if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int dhcp_open(const struct unet_link *link, struct dhcp_client *c)
{
	memset(c, 0, sizeof(*c));
	c->pkt_fd = -1;
	memcpy(c->mac, link->mac, 6);
	c->udp_fd = open_udp_socket(link);
	if (c->udp_fd < 0)
		return c->udp_fd;
	c->pkt_fd = open_packet_socket(link);
	return 0;
}

static void dhcp_close(struct dhcp_client *c)
{
	if (c->udp_fd >= 0)
		close(c->udp_fd);
	if (c->pkt_fd >= 0)
		close(c->pkt_fd);
}

static int send_msg(int fd, const unsigned char *msg, size_t len,
		    struct in_addr dst)
{
	struct sockaddr_in sa;

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(DHCP_SERVER_PORT);
	sa.sin_addr = dst;
	if (sendto(fd, msg, len, 0, (struct sockaddr *)&sa, sizeof(sa)) < 0)
		return -errno;
	return 0;
}

/* Decodes one domain from a DHCP domain-search value (RFC 3397): labels
 * and compression pointers (0xC0..) into earlier bytes of the same value.
 * Appends the dotted name (no trailing dot) to out. Returns bytes consumed
 * in the top-level stream, or -1 on malformed input. */
static int decode_search_domain(const unsigned char *v, size_t vlen,
				size_t off, char *out, size_t outsize)
{
	size_t pos = off, olen = 0, jumps = 0;
	size_t o = 0;

	for (;;) {
		unsigned char lab;

		if (pos >= vlen)
			return -1;
		lab = v[pos];
		if (lab == 0) {
			pos++;
			break;
		}
		if ((lab & 0xc0) == 0xc0) {
			size_t target;

			if (pos + 1 >= vlen)
				return -1;
			target = ((size_t)(lab & 0x3f) << 8) | v[pos + 1];
			if (target >= off || ++jumps > 8)
				return -1;
			if (olen == 0)
				olen = pos + 2 - off;
			pos = target;
			continue;
		}
		if (lab > 63 || pos + 1 + lab > vlen)
			return -1;
		if (o) {
			if (o + 1 >= outsize)
				return -1;
			out[o++] = '.';
		}
		if (o + lab >= outsize)
			return -1;
		memcpy(out + o, v + pos + 1, lab);
		o += lab;
		pos += 1 + lab;
	}
	if (o == 0 || o >= outsize)
		return -1;
	out[o] = '\0';
	if (olen == 0)
		olen = pos - off;
	return (int)olen;
}

/* Parses a domain-search value into rep->search. Malformed entries stop
 * parsing but keep the domains decoded so far. */
static void parse_search_list(const unsigned char *v, size_t vlen,
			      struct dhcp_reply *rep)
{
	size_t off = 0;

	while (off < vlen && rep->nsearch < UNET_MAX_SEARCH) {
		char name[UNET_DOMAIN_MAX + 1];
		int used = decode_search_domain(v, vlen, off, name, sizeof(name));

		if (used <= 0)
			break;
		if (unet_valid_domain(name) == 0)
			snprintf(rep->search[rep->nsearch++],
				 sizeof(rep->search[0]), "%s", name);
		off += (size_t)used;
	}
}

static int parse_options(const unsigned char *o, size_t len,
			 struct dhcp_reply *rep)
{
	size_t i = 0;

	while (i < len) {
		uint8_t code = o[i++];
		uint8_t olen;
		const unsigned char *v;

		if (code == OPT_PAD)
			continue;
		if (code == OPT_END)
			break;
		if (i >= len)
			return -EBADMSG;
		olen = o[i++];
		if (i + olen > len)
			return -EBADMSG;
		v = o + i;

		switch (code) {
		case OPT_MSGTYPE:
			if (olen == 1)
				rep->type = v[0];
			break;
		case OPT_SUBNET:
			if (olen == 4) {
				uint32_t m = ntohl(*(const uint32_t *)v);

				rep->prefixlen = 0;
				while (m & 0x80000000u) {
					rep->prefixlen++;
					m <<= 1;
				}
				rep->has_mask = 1;
			}
			break;
		case OPT_ROUTER:
			if (olen >= 4 && !rep->has_gateway) {
				memcpy(&rep->gateway, v, 4);
				rep->has_gateway = 1;
			}
			break;
		case OPT_DNS:
			for (uint8_t k = 0; k + 4 <= olen &&
			     rep->ndns < UNET_MAX_DNS; k += 4) {
				struct unet_addr *a = &rep->dns[rep->ndns++];

				memset(a, 0, sizeof(*a));
				a->family = AF_INET;
				memcpy(&a->addr.v4, v + k, 4);
			}
			break;
		case OPT_LEASE:
			if (olen == 4) {
				rep->lease = ntohl(*(const uint32_t *)v);
				rep->has_lease = 1;
			}
			break;
		case OPT_T1:
			if (olen == 4) {
				rep->t1 = ntohl(*(const uint32_t *)v);
				rep->has_t1 = 1;
			}
			break;
		case OPT_SERVER_ID:
			if (olen == 4) {
				memcpy(&rep->server_id, v, 4);
				rep->has_server = 1;
			}
			break;
		case OPT_DOMAIN_SEARCH:
			parse_search_list(v, olen, rep);
			break;
		case OPT_DOMAIN_NAME:
			if (rep->nsearch == 0 && olen > 0 &&
			    olen <= UNET_DOMAIN_MAX) {
				char name[UNET_DOMAIN_MAX + 1];

				memcpy(name, v, olen);
				name[olen] = '\0';
				if (unet_valid_domain(name) == 0)
					snprintf(rep->search[rep->nsearch++],
						 sizeof(rep->search[0]), "%s", name);
			}
			break;
		default:
			break;
		}
		i += olen;
	}
	return 0;
}

/*
 * Extracts a DHCP payload from one AF_PACKET frame. Verifies the Ethernet
 * header (optionally VLAN-tagged), IPv4/UDP shape, ports 67->68, and that
 * the frame was not sent by ourselves. Returns the payload length or -1.
 */
static ssize_t extract_packet(const unsigned char *frame, size_t flen,
			      const unsigned char our_mac[6],
			      unsigned char *out, size_t outsize)
{
	size_t off = 14;	/* sizeof(struct ethhdr) */
	uint16_t etype;
	const struct iphdr *ip;
	const struct udphdr *udp;
	size_t ip_len, udp_len, pay_len;

	if (flen < off + 2)
		return -1;
	etype = (uint16_t)((frame[12] << 8) | frame[13]);
	if (etype == ETH_P_8021Q || etype == ETH_P_8021AD) {
		if (flen < off + 6)
			return -1;
		etype = (uint16_t)((frame[16] << 8) | frame[17]);
		off += 4;
	}
	if (etype != ETH_P_IP)
		return -1;
	/* Drop frames we transmitted ourselves (PACKET_OUTGOING). */
	if (memcmp(frame + 6, our_mac, 6) == 0)
		return -1;
	if (flen < off + sizeof(*ip))
		return -1;
	ip = (const struct iphdr *)(frame + off);
	if (ip->version != 4 || ip->protocol != IPPROTO_UDP)
		return -1;
	ip_len = (size_t)ip->ihl * 4;
	if (ip_len < sizeof(*ip) || flen < off + ip_len + sizeof(*udp))
		return -1;
	udp = (const struct udphdr *)(frame + off + ip_len);
	if (ntohs(udp->source) != DHCP_SERVER_PORT ||
	    ntohs(udp->dest) != DHCP_CLIENT_PORT)
		return -1;
	udp_len = ntohs(udp->len);
	if (udp_len < sizeof(*udp))
		return -1;
	pay_len = udp_len - sizeof(*udp);
	if (pay_len > outsize || flen < off + ip_len + udp_len)
		return -1;
	memcpy(out, frame + off + ip_len + sizeof(*udp), pay_len);
	return (ssize_t)pay_len;
}

/*
 * Waits for a reply that matches xid and our MAC and whose type is `want`
 * (or DHCPNAK when `want` is DHCPACK). Returns 0 with *rep filled in, or a
 * negative errno: -ETIMEDOUT at deadline, -EINTR on a stop request,
 * -EACCES on NAK.
 */
static int wait_reply(struct dhcp_client *c, uint32_t xid,
		      int want, int64_t deadline_ms, struct dhcp_reply *rep)
{
	unsigned char buf[DHCP_MSG_MAX];
	unsigned char frame[DHCP_MSG_MAX + 64];

	for (;;) {
		int64_t left = deadline_ms - unet_mono_ms();
		struct pollfd pfds[2];
		int nfds = 1, pr;
		const unsigned char *pay = NULL;
		size_t pay_len = 0;
		uint32_t got_xid;

		if (unet_stop_requested)
			return -EINTR;
		if (left <= 0)
			return -ETIMEDOUT;

		pfds[0].fd = c->pkt_fd >= 0 ? c->pkt_fd : c->udp_fd;
		pfds[0].events = POLLIN;
		pfds[0].revents = 0;
		if (c->pkt_fd >= 0) {
			pfds[1].fd = c->udp_fd;
			pfds[1].events = POLLIN;
			pfds[1].revents = 0;
			nfds = 2;
		}
		pr = poll(pfds, nfds, (int)(left > 1000 ? 1000 : left));
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (pr == 0)
			continue;

		if (c->pkt_fd >= 0 && (pfds[0].revents & POLLIN)) {
			ssize_t n = recv(c->pkt_fd, frame, sizeof(frame), 0);

			if (n < 0) {
				if (errno == EINTR || errno == EAGAIN)
					continue;
				return -errno;
			}
			ssize_t plen = extract_packet(frame, (size_t)n, c->mac,
						      buf, sizeof(buf));

			if (plen < 0)
				continue;
			pay = buf;
			pay_len = (size_t)plen;
		} else if (c->pkt_fd >= 0) {
			/* Woke on the UDP fallback socket. */
			ssize_t n = recv(c->udp_fd, buf, sizeof(buf), 0);

			if (n < 0) {
				if (errno == EINTR || errno == EAGAIN)
					continue;
				return -errno;
			}
			pay = buf;
			pay_len = (size_t)n;
		} else {
			ssize_t n = recv(c->udp_fd, buf, sizeof(buf), 0);

			if (n < 0) {
				if (errno == EINTR || errno == EAGAIN)
					continue;
				return -errno;
			}
			pay = buf;
			pay_len = (size_t)n;
		}

		if (pay_len < DHCP_OPTS_OFF + 1 || pay[0] != DHCP_BOOTREPLY)
			continue;
		got_xid = ((uint32_t)pay[4] << 24) | ((uint32_t)pay[5] << 16) |
			  ((uint32_t)pay[6] << 8) | pay[7];
		if (got_xid != xid)
			continue;
		if (memcmp(pay + 28, c->mac, 6) != 0)
			continue;
		if (pay[236] != 0x63 || pay[237] != 0x82 ||
		    pay[238] != 0x53 || pay[239] != 0x63)
			continue;

		memset(rep, 0, sizeof(*rep));
		rep->xid = xid;
		memcpy(&rep->yiaddr, pay + 16, 4);
		if (parse_options(pay + DHCP_OPTS_OFF, pay_len - DHCP_OPTS_OFF,
				  rep) < 0)
			continue;

		if (rep->type == DHCPNAK && want == DHCPACK)
			return -EACCES;
		if (rep->type == want)
			return 0;
	}
}

static void fill_netcfg(const struct dhcp_reply *rep, struct unet_netcfg *out,
			uint32_t *lease_s)
{
	uint32_t lease = rep->has_lease ? rep->lease : UNET_LEASE_DEFAULT_S;

	if (lease < UNET_LEASE_MIN_S)
		lease = UNET_LEASE_MIN_S;

	memset(out, 0, sizeof(*out));
	out->has_address = 1;
	out->address = rep->yiaddr;
	out->prefixlen = rep->has_mask ? rep->prefixlen : 24;
	out->has_gateway = rep->has_gateway;
	out->gateway = rep->gateway;
	out->ndns = rep->ndns;
	memcpy(out->dns, rep->dns, sizeof(rep->dns));
	out->has_server = rep->has_server;
	out->server_id = rep->server_id;
	out->proto = RTPROT_DHCP;
	out->nsearch = rep->nsearch;
	memcpy(out->search, rep->search, sizeof(rep->search));
	*lease_s = lease;
}

static int random_xid(uint32_t *xid)
{
	ssize_t n = getrandom(xid, sizeof(*xid), 0);

	if (n != (ssize_t)sizeof(*xid))
		return n < 0 ? -errno : -EIO;
	return 0;
}

int unet_dhcp_acquire(const struct unet_link *link, unsigned int timeout_s,
		      struct unet_netcfg *out, uint32_t *lease_s)
{
	unsigned char msg[DHCP_MSG_MAX];
	struct dhcp_reply offer, ack;
	struct dhcp_client c;
	struct in_addr any = { htonl(INADDR_BROADCAST) };
	struct in_addr req_ip, server;
	int64_t deadline = unet_mono_ms() + (int64_t)timeout_s * 1000;
	size_t len;
	uint32_t xid;
	int r;

	if (link->mac_len != 6)
		return -EINVAL;
	if ((r = random_xid(&xid)) < 0)
		return r;
	if ((r = dhcp_open(link, &c)) < 0)
		return r;

	/* DISCOVER, resending until an OFFER arrives or time runs out. */
	for (;;) {
		int64_t step = unet_mono_ms() + DHCP_RESEND_MS;

		if ((r = build_msg(msg, sizeof(msg), link, xid, DHCPDISCOVER,
				   (struct in_addr){ 0 }, NULL, NULL, &len)) < 0)
			goto out;
		if ((r = send_msg(c.udp_fd, msg, len, any)) < 0)
			goto out;
		if (step > deadline)
			step = deadline;
		r = wait_reply(&c, xid, DHCPOFFER, step, &offer);
		if (r == 0)
			break;
		if (r != -ETIMEDOUT)
			goto out;
		if (unet_mono_ms() >= deadline) {
			r = -ETIMEDOUT;
			goto out;
		}
	}

	/* REQUEST the offered address, resending until ACK, NAK, or timeout. */
	req_ip = offer.yiaddr;
	server = offer.has_server ? offer.server_id : any;
	deadline = unet_mono_ms() + (int64_t)timeout_s * 1000;
	for (;;) {
		int64_t step = unet_mono_ms() + DHCP_RESEND_MS;

		if ((r = build_msg(msg, sizeof(msg), link, xid, DHCPREQUEST,
				   (struct in_addr){ 0 }, &req_ip, &server, &len)) < 0)
			goto out;
		if ((r = send_msg(c.udp_fd, msg, len, any)) < 0)
			goto out;
		if (step > deadline)
			step = deadline;
		r = wait_reply(&c, xid, DHCPACK, step, &ack);
		if (r == 0)
			break;
		if (r != -ETIMEDOUT)
			goto out;
		if (unet_mono_ms() >= deadline) {
			r = -ETIMEDOUT;
			goto out;
		}
	}

	if (!ack.has_server && offer.has_server) {
		ack.has_server = 1;
		ack.server_id = offer.server_id;
	}
	if (!ack.has_server) {
		/* Renewal needs the server identifier; refuse to proceed without it. */
		r = -EPROTO;
		goto out;
	}
	fill_netcfg(&ack, out, lease_s);
	r = 0;

out:
	dhcp_close(&c);
	return r;
}

int unet_dhcp_renew(const struct unet_link *link,
		    const struct unet_netcfg *cur, unsigned int timeout_s,
		    struct unet_netcfg *out, uint32_t *lease_s)
{
	unsigned char msg[DHCP_MSG_MAX];
	struct dhcp_reply ack;
	struct dhcp_client c;
	int64_t deadline = unet_mono_ms() + (int64_t)timeout_s * 1000;
	size_t len;
	uint32_t xid;
	int r;

	if (link->mac_len != 6)
		return -EINVAL;
	if (!cur->has_server)
		return -EINVAL;
	if ((r = random_xid(&xid)) < 0)
		return r;
	if ((r = dhcp_open(link, &c)) < 0)
		return r;

	/* RENEWING state: unicast REQUEST with ciaddr set, no requested-IP. */
	if ((r = build_msg(msg, sizeof(msg), link, xid, DHCPREQUEST,
			   cur->address, NULL, NULL, &len)) < 0)
		goto out;

	for (;;) {
		int64_t step = unet_mono_ms() + DHCP_RESEND_MS;

		if ((r = send_msg(c.udp_fd, msg, len, cur->server_id)) < 0)
			goto out;
		if (step > deadline)
			step = deadline;
		r = wait_reply(&c, xid, DHCPACK, step, &ack);
		if (r == 0)
			break;
		if (r != -ETIMEDOUT || unet_mono_ms() >= deadline)
			goto out;
	}

	if (ack.yiaddr.s_addr != cur->address.s_addr) {
		r = -EADDRNOTAVAIL;
		goto out;
	}
	if (!ack.has_server) {
		ack.has_server = 1;
		ack.server_id = cur->server_id;
	}
	fill_netcfg(&ack, out, lease_s);
	r = 0;

out:
	dhcp_close(&c);
	return r;
}
