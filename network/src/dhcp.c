/*
 * dhcp.c - minimal DHCPv4 client (RFC 2131/2132) for a single Ethernet link.
 *
 * The client binds a UDP socket to 0.0.0.0:68 and pins it to the link with
 * SO_BINDTODEVICE, so it can run before the link has an address. It supports
 * the DORA exchange (DISCOVER, OFFER, REQUEST, ACK) and unicast renewal. It
 * does not implement DHCP INFORM, DECLINE, rebinding, or client-side ARP
 * conflict checks.
 */
#include "uinit-net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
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
	struct in_addr dns[UNET_MAX_DNS];
	int has_lease;
	uint32_t lease;
	int has_t1;
	uint32_t t1;
	int has_server;
	struct in_addr server_id;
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
						OPT_LEASE, OPT_T1, OPT_T2 };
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

static int open_client_socket(const struct unet_link *link)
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
			     rep->ndns < UNET_MAX_DNS; k += 4)
				memcpy(&rep->dns[rep->ndns++], v + k, 4);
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
		default:
			break;
		}
		i += olen;
	}
	return 0;
}

/*
 * Waits for a reply that matches xid and our MAC and whose type is `want`
 * (or DHCPNAK when `want` is DHCPACK). Returns 0 with *rep filled in, or a
 * negative errno: -ETIMEDOUT at deadline, -EINTR on a stop request,
 * -EACCES on NAK.
 */
static int wait_reply(int fd, const struct unet_link *link, uint32_t xid,
		      int want, int64_t deadline_ms, struct dhcp_reply *rep)
{
	unsigned char buf[DHCP_MSG_MAX];

	for (;;) {
		int64_t left = deadline_ms - unet_mono_ms();
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		ssize_t n;
		uint32_t got_xid;

		if (unet_stop_requested)
			return -EINTR;
		if (left <= 0)
			return -ETIMEDOUT;
		if (poll(&pfd, 1, (int)(left > 1000 ? 1000 : left)) < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (!(pfd.revents & POLLIN))
			continue;

		n = recv(fd, buf, sizeof(buf), 0);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return -errno;
		}
		if ((size_t)n < DHCP_OPTS_OFF + 1 || buf[0] != DHCP_BOOTREPLY)
			continue;
		got_xid = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) |
			  ((uint32_t)buf[6] << 8) | buf[7];
		if (got_xid != xid)
			continue;
		if (memcmp(buf + 28, link->mac, 6) != 0)
			continue;
		if (buf[236] != 0x63 || buf[237] != 0x82 ||
		    buf[238] != 0x53 || buf[239] != 0x63)
			continue;

		memset(rep, 0, sizeof(*rep));
		rep->xid = xid;
		memcpy(&rep->yiaddr, buf + 16, 4);
		if (parse_options(buf + DHCP_OPTS_OFF, (size_t)n - DHCP_OPTS_OFF,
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
	out->address = rep->yiaddr;
	out->prefixlen = rep->has_mask ? rep->prefixlen : 24;
	out->has_gateway = rep->has_gateway;
	out->gateway = rep->gateway;
	out->ndns = rep->ndns;
	memcpy(out->dns, rep->dns, sizeof(rep->dns));
	out->has_server = rep->has_server;
	out->server_id = rep->server_id;
	out->proto = RTPROT_DHCP;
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
	struct in_addr any = { htonl(INADDR_BROADCAST) };
	struct in_addr req_ip, server;
	int64_t deadline = unet_mono_ms() + (int64_t)timeout_s * 1000;
	size_t len;
	uint32_t xid;
	int fd, r;

	if (link->mac_len != 6)
		return -EINVAL;
	if ((r = random_xid(&xid)) < 0)
		return r;
	if ((fd = open_client_socket(link)) < 0)
		return fd;

	/* DISCOVER, resending until an OFFER arrives or time runs out. */
	for (;;) {
		int64_t step = unet_mono_ms() + DHCP_RESEND_MS;

		if ((r = build_msg(msg, sizeof(msg), link, xid, DHCPDISCOVER,
				   (struct in_addr){ 0 }, NULL, NULL, &len)) < 0)
			goto out;
		if ((r = send_msg(fd, msg, len, any)) < 0)
			goto out;
		if (step > deadline)
			step = deadline;
		r = wait_reply(fd, link, xid, DHCPOFFER, step, &offer);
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
		if ((r = send_msg(fd, msg, len, any)) < 0)
			goto out;
		if (step > deadline)
			step = deadline;
		r = wait_reply(fd, link, xid, DHCPACK, step, &ack);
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
	close(fd);
	return r;
}

int unet_dhcp_renew(const struct unet_link *link,
		    const struct unet_netcfg *cur, unsigned int timeout_s,
		    struct unet_netcfg *out, uint32_t *lease_s)
{
	unsigned char msg[DHCP_MSG_MAX];
	struct dhcp_reply ack;
	int64_t deadline = unet_mono_ms() + (int64_t)timeout_s * 1000;
	size_t len;
	uint32_t xid;
	int fd, r;

	if (link->mac_len != 6)
		return -EINVAL;
	if (!cur->has_server)
		return -EINVAL;
	if ((r = random_xid(&xid)) < 0)
		return r;
	if ((fd = open_client_socket(link)) < 0)
		return fd;

	/* RENEWING state: unicast REQUEST with ciaddr set, no requested-IP. */
	if ((r = build_msg(msg, sizeof(msg), link, xid, DHCPREQUEST,
			   cur->address, NULL, NULL, &len)) < 0)
		goto out;

	for (;;) {
		int64_t step = unet_mono_ms() + DHCP_RESEND_MS;

		if ((r = send_msg(fd, msg, len, cur->server_id)) < 0)
			goto out;
		if (step > deadline)
			step = deadline;
		r = wait_reply(fd, link, xid, DHCPACK, step, &ack);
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
	close(fd);
	return r;
}
