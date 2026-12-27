/*
 * nl.c - minimal rtnetlink client for links, IPv4 addresses and the IPv4
 * default route. Uses only the kernel UAPI headers and raw AF_NETLINK
 * sockets, so no libmnl or iproute2 is needed on the device.
 */
#include "uinit-net.h"

#include <errno.h>
#include <stdio.h>
#include <linux/if.h>
#include <linux/if_addr.h>
#include <linux/if_arp.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define NL_BUF_SIZE   32768
#define NL_MSG_SIZE   1024
#define NL_ATTR_MAX   64
#define NL_ADDR_MAX   16

struct unet_nl {
	int fd;
	uint32_t seq;
	unsigned char rbuf[NL_BUF_SIZE];
};

/* A request: the netlink header followed by its fixed body and attributes. */
struct nl_req {
	struct nlmsghdr nh;
	unsigned char body[NL_MSG_SIZE];
};

typedef int (*nl_cb)(struct nlmsghdr *nh, void *arg);

static void req_init(struct nl_req *r, uint16_t type, uint16_t flags,
		     const void *fixed, size_t flen)
{
	memset(r, 0, sizeof(*r));
	r->nh.nlmsg_len = NLMSG_LENGTH(flen);
	r->nh.nlmsg_type = type;
	r->nh.nlmsg_flags = NLM_F_REQUEST | flags;
	if (flen)
		memcpy(r->body, fixed, flen);
}

static int put_attr(struct nl_req *r, unsigned short type, const void *data,
		    size_t len)
{
	size_t off = NLMSG_ALIGN(r->nh.nlmsg_len);
	size_t need = RTA_LENGTH(len);
	struct rtattr *rta;

	if (off + RTA_ALIGN(need) > sizeof(*r))
		return -EMSGSIZE;
	/* Derive the base from the whole request object, not the nh member:
	 * newer GCC diagnoses writes past the member as stringop-overflow. */
	unsigned char *base = (unsigned char *)r;

	rta = (struct rtattr *)(base + off);
	rta->rta_type = type;
	rta->rta_len = (unsigned short)need;
	if (len)
		memcpy(base + off + RTA_LENGTH(0), data, len);
	r->nh.nlmsg_len = off + RTA_ALIGN(need);
	return 0;
}

static void parse_rta(struct rtattr **tb, int max, const struct rtattr *rta,
		      int len)
{
	memset(tb, 0, sizeof(*tb) * (size_t)(max + 1));
	for (; RTA_OK(rta, len); rta = RTA_NEXT(rta, len)) {
		if (rta->rta_type <= max && !tb[rta->rta_type])
			tb[rta->rta_type] = (struct rtattr *)rta;
	}
}

/*
 * Sends one request and consumes replies with a matching sequence number.
 * Dumps finish at NLMSG_DONE; other requests finish at their NLMSG_ERROR
 * acknowledgement. Returns 0 or a negative errno.
 */
static int nl_transact(struct unet_nl *nl, struct nl_req *r, nl_cb cb,
		       void *arg)
{
	int dump = (r->nh.nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
	uint32_t seq = ++nl->seq;

	r->nh.nlmsg_seq = seq;
	r->nh.nlmsg_pid = 0;
	if (send(nl->fd, &r->nh, r->nh.nlmsg_len, 0) < 0)
		return -errno;

	for (;;) {
		ssize_t n = recv(nl->fd, nl->rbuf, sizeof(nl->rbuf), 0);
		struct nlmsghdr *m;

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		for (m = (struct nlmsghdr *)nl->rbuf; NLMSG_OK(m, (int)n);
		     m = NLMSG_NEXT(m, n)) {
			if (m->nlmsg_seq != seq)
				continue;
			if (m->nlmsg_type == NLMSG_ERROR) {
				struct nlmsgerr *e = NLMSG_DATA(m);

				return e->error;	/* 0 on success */
			}
			if (m->nlmsg_type == NLMSG_DONE)
				return 0;
			if (cb) {
				int rc = cb(m, arg);

				if (rc < 0)
					return rc;
			}
		}
		if (!dump && n == 0)
			return -EPROTO;
	}
}

int unet_nl_open(struct unet_nl **out)
{
	struct unet_nl *nl;
	struct sockaddr_nl sa;

	nl = calloc(1, sizeof(*nl));
	if (!nl)
		return -ENOMEM;
	nl->fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (nl->fd < 0) {
		int e = -errno;

		free(nl);
		return e;
	}
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	if (bind(nl->fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		int e = -errno;

		close(nl->fd);
		free(nl);
		return e;
	}
	*out = nl;
	return 0;
}

void unet_nl_close(struct unet_nl *nl)
{
	if (!nl)
		return;
	close(nl->fd);
	free(nl);
}

/* ---- links -------------------------------------------------------------- */

struct link_ctx {
	struct unet_link *links;
	int max;
	int count;
};

static int cb_link(struct nlmsghdr *nh, void *arg)
{
	struct link_ctx *c = arg;
	struct ifinfomsg *ifi;
	struct rtattr *tb[NL_ATTR_MAX + 1];
	struct unet_link *l;

	if (nh->nlmsg_type != RTM_NEWLINK)
		return 0;
	if (nh->nlmsg_len < NLMSG_LENGTH(sizeof(*ifi)))
		return -EBADMSG;
	if (c->count >= c->max)
		return 0;

	ifi = NLMSG_DATA(nh);
	parse_rta(tb, NL_ATTR_MAX, IFLA_RTA(ifi), (int)IFLA_PAYLOAD(nh));

	l = &c->links[c->count++];
	memset(l, 0, sizeof(*l));
	l->index = ifi->ifi_index;
	l->arphrd = ifi->ifi_type;
	l->flags = ifi->ifi_flags;
	if (tb[IFLA_IFNAME])
		snprintf(l->name, sizeof(l->name), "%s",
			 (const char *)RTA_DATA(tb[IFLA_IFNAME]));
	if (tb[IFLA_ADDRESS] && RTA_PAYLOAD(tb[IFLA_ADDRESS]) <= sizeof(l->mac)) {
		l->mac_len = (int)RTA_PAYLOAD(tb[IFLA_ADDRESS]);
		memcpy(l->mac, RTA_DATA(tb[IFLA_ADDRESS]), (size_t)l->mac_len);
	}
	return 0;
}

int unet_nl_list_links(struct unet_nl *nl, struct unet_link *links, int max,
		       int *count)
{
	struct link_ctx ctx = { links, max, 0 };
	struct ifinfomsg ifi;
	struct nl_req r;
	int rc;

	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	req_init(&r, RTM_GETLINK, NLM_F_DUMP, &ifi, sizeof(ifi));
	rc = nl_transact(nl, &r, cb_link, &ctx);
	*count = ctx.count;
	return rc;
}

int unet_nl_link_up(struct unet_nl *nl, int index)
{
	struct ifinfomsg ifi;
	struct nl_req r;

	memset(&ifi, 0, sizeof(ifi));
	ifi.ifi_family = AF_UNSPEC;
	ifi.ifi_index = index;
	ifi.ifi_flags = IFF_UP;
	ifi.ifi_change = IFF_UP;
	req_init(&r, RTM_NEWLINK, NLM_F_ACK, &ifi, sizeof(ifi));
	return nl_transact(nl, &r, NULL, NULL);
}

/* ---- IPv4 addresses ----------------------------------------------------- */

struct addr_ctx {
	int index;
	int n;
	struct in_addr addr[NL_ADDR_MAX];
	int prefixlen[NL_ADDR_MAX];
};

static int cb_addr(struct nlmsghdr *nh, void *arg)
{
	struct addr_ctx *c = arg;
	struct ifaddrmsg *ifa;
	struct rtattr *tb[NL_ATTR_MAX + 1];
	struct rtattr *local;

	if (nh->nlmsg_type != RTM_NEWADDR)
		return 0;
	if (nh->nlmsg_len < NLMSG_LENGTH(sizeof(*ifa)))
		return -EBADMSG;
	ifa = NLMSG_DATA(nh);
	if (ifa->ifa_family != AF_INET || (int)ifa->ifa_index != c->index)
		return 0;
	if (c->n >= NL_ADDR_MAX)
		return 0;

	parse_rta(tb, NL_ATTR_MAX, IFA_RTA(ifa), (int)IFA_PAYLOAD(nh));
	local = tb[IFA_LOCAL] ? tb[IFA_LOCAL] : tb[IFA_ADDRESS];
	if (!local || RTA_PAYLOAD(local) != sizeof(struct in_addr))
		return 0;
	memcpy(&c->addr[c->n], RTA_DATA(local), sizeof(struct in_addr));
	c->prefixlen[c->n] = ifa->ifa_prefixlen;
	c->n++;
	return 0;
}

int unet_nl_addr_flush4(struct unet_nl *nl, int index)
{
	struct addr_ctx ctx;
	struct ifaddrmsg ifa;
	struct nl_req r;
	int i, rc;

	memset(&ctx, 0, sizeof(ctx));
	ctx.index = index;
	memset(&ifa, 0, sizeof(ifa));
	ifa.ifa_family = AF_INET;
	req_init(&r, RTM_GETADDR, NLM_F_DUMP, &ifa, sizeof(ifa));
	rc = nl_transact(nl, &r, cb_addr, &ctx);
	if (rc < 0)
		return rc;

	for (i = 0; i < ctx.n; i++) {
		memset(&ifa, 0, sizeof(ifa));
		ifa.ifa_family = AF_INET;
		ifa.ifa_prefixlen = (unsigned char)ctx.prefixlen[i];
		ifa.ifa_index = (unsigned int)index;
		req_init(&r, RTM_DELADDR, NLM_F_ACK, &ifa, sizeof(ifa));
		rc = put_attr(&r, IFA_LOCAL, &ctx.addr[i], sizeof(struct in_addr));
		if (rc < 0)
			return rc;
		rc = nl_transact(nl, &r, NULL, NULL);
		if (rc < 0 && rc != -EADDRNOTAVAIL)
			return rc;
	}
	return 0;
}

int unet_nl_addr_add4(struct unet_nl *nl, int index, struct in_addr addr,
		      int prefixlen)
{
	struct ifaddrmsg ifa;
	struct in_addr brd;
	uint32_t mask;
	struct nl_req r;
	int rc;

	if (prefixlen < 0 || prefixlen > 32)
		return -EINVAL;
	mask = prefixlen == 0 ? 0 : htonl(0xffffffffu << (32 - prefixlen));
	brd.s_addr = addr.s_addr | ~mask;

	memset(&ifa, 0, sizeof(ifa));
	ifa.ifa_family = AF_INET;
	ifa.ifa_prefixlen = (unsigned char)prefixlen;
	ifa.ifa_scope = RT_SCOPE_UNIVERSE;
	ifa.ifa_index = (unsigned int)index;
	req_init(&r, RTM_NEWADDR, NLM_F_CREATE | NLM_F_REPLACE | NLM_F_ACK,
		 &ifa, sizeof(ifa));
	if ((rc = put_attr(&r, IFA_LOCAL, &addr, sizeof(addr))) < 0 ||
	    (rc = put_attr(&r, IFA_ADDRESS, &addr, sizeof(addr))) < 0 ||
	    (rc = put_attr(&r, IFA_BROADCAST, &brd, sizeof(brd))) < 0)
		return rc;
	return nl_transact(nl, &r, NULL, NULL);
}

/* ---- IPv4 default route ------------------------------------------------- */

int unet_nl_route_default4(struct unet_nl *nl, int index, int has_gw,
			   struct in_addr gw, unsigned char proto)
{
	struct rtmsg rm;
	struct nl_req r;
	uint32_t oif = (uint32_t)index;
	int rc;

	memset(&rm, 0, sizeof(rm));
	rm.rtm_family = AF_INET;
	rm.rtm_dst_len = 0;
	rm.rtm_table = RT_TABLE_MAIN;
	rm.rtm_protocol = proto;
	rm.rtm_scope = has_gw ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK;
	rm.rtm_type = RTN_UNICAST;
	req_init(&r, RTM_NEWROUTE, NLM_F_CREATE | NLM_F_REPLACE | NLM_F_ACK,
		 &rm, sizeof(rm));
	if (has_gw &&
	    (rc = put_attr(&r, RTA_GATEWAY, &gw, sizeof(gw))) < 0)
		return rc;
	if ((rc = put_attr(&r, RTA_OIF, &oif, sizeof(oif))) < 0)
		return rc;
	return nl_transact(nl, &r, NULL, NULL);
}

/*
 * Removes the IPv4 default route(s) bound to `index`. Returns -ESRCH when
 * there is no such route, which callers treat as already clean.
 */
int unet_nl_route_default4_del(struct unet_nl *nl, int index)
{
	struct rtmsg rm;
	struct nl_req r;
	uint32_t oif = (uint32_t)index;
	int rc;

	memset(&rm, 0, sizeof(rm));
	rm.rtm_family = AF_INET;
	rm.rtm_dst_len = 0;
	rm.rtm_table = RT_TABLE_MAIN;
	req_init(&r, RTM_DELROUTE, NLM_F_ACK, &rm, sizeof(rm));
	rc = put_attr(&r, RTA_OIF, &oif, sizeof(oif));
	if (rc < 0)
		return rc;
	return nl_transact(nl, &r, NULL, NULL);
}

/* ---- IPv6 addresses and default route ----------------------------------- */

int unet_nl_addr_add6(struct unet_nl *nl, int index,
		      const struct in6_addr *addr, int prefixlen)
{
	struct ifaddrmsg ifa;
	struct nl_req r;
	int rc;

	if (prefixlen < 0 || prefixlen > 128)
		return -EINVAL;
	memset(&ifa, 0, sizeof(ifa));
	ifa.ifa_family = AF_INET6;
	ifa.ifa_prefixlen = (unsigned char)prefixlen;
	ifa.ifa_scope = RT_SCOPE_UNIVERSE;
	ifa.ifa_index = (unsigned int)index;
	req_init(&r, RTM_NEWADDR, NLM_F_CREATE | NLM_F_REPLACE | NLM_F_ACK,
		 &ifa, sizeof(ifa));
	if ((rc = put_attr(&r, IFA_ADDRESS, addr, sizeof(*addr))) < 0)
		return rc;
	return nl_transact(nl, &r, NULL, NULL);
}

int unet_nl_addr_del6(struct unet_nl *nl, int index,
		      const struct in6_addr *addr, int prefixlen)
{
	struct ifaddrmsg ifa;
	struct nl_req r;
	int rc;

	if (prefixlen < 0 || prefixlen > 128)
		return -EINVAL;
	memset(&ifa, 0, sizeof(ifa));
	ifa.ifa_family = AF_INET6;
	ifa.ifa_prefixlen = (unsigned char)prefixlen;
	ifa.ifa_index = (unsigned int)index;
	req_init(&r, RTM_DELADDR, NLM_F_ACK, &ifa, sizeof(ifa));
	if ((rc = put_attr(&r, IFA_ADDRESS, addr, sizeof(*addr))) < 0)
		return rc;
	rc = nl_transact(nl, &r, NULL, NULL);
	return rc == -EADDRNOTAVAIL ? 0 : rc;
}

int unet_nl_route_default6(struct unet_nl *nl, int index, int has_gw,
			   const struct in6_addr *gw, unsigned char proto)
{
	struct rtmsg rm;
	struct nl_req r;
	uint32_t oif = (uint32_t)index;
	int rc;

	memset(&rm, 0, sizeof(rm));
	rm.rtm_family = AF_INET6;
	rm.rtm_dst_len = 0;
	rm.rtm_table = RT_TABLE_MAIN;
	rm.rtm_protocol = proto;
	rm.rtm_scope = has_gw ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK;
	rm.rtm_type = RTN_UNICAST;
	req_init(&r, RTM_NEWROUTE, NLM_F_CREATE | NLM_F_REPLACE | NLM_F_ACK,
		 &rm, sizeof(rm));
	if (has_gw &&
	    (rc = put_attr(&r, RTA_GATEWAY, gw, sizeof(*gw))) < 0)
		return rc;
	if ((rc = put_attr(&r, RTA_OIF, &oif, sizeof(oif))) < 0)
		return rc;
	return nl_transact(nl, &r, NULL, NULL);
}

int unet_nl_route_default6_del(struct unet_nl *nl, int index)
{
	struct rtmsg rm;
	struct nl_req r;
	uint32_t oif = (uint32_t)index;
	int rc;

	memset(&rm, 0, sizeof(rm));
	rm.rtm_family = AF_INET6;
	rm.rtm_dst_len = 0;
	rm.rtm_table = RT_TABLE_MAIN;
	req_init(&r, RTM_DELROUTE, NLM_F_ACK, &rm, sizeof(rm));
	rc = put_attr(&r, RTA_OIF, &oif, sizeof(oif));
	if (rc < 0)
		return rc;
	rc = nl_transact(nl, &r, NULL, NULL);
	return rc == -ESRCH ? 0 : rc;
}
