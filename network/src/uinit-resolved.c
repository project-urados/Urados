/*
 * uinit-resolved - Urados DNS forwarder.
 *
 * Listens on a loopback UDP address (default 127.0.0.53:53) and relays each
 * query to the upstream servers that uinit-netd publishes in
 * run/network/upstream-dns.conf. The upstream list is re-read for every
 * query, so changes made by netd take effect without a restart.
 *
 * Behavior:
 *   - Each query is forwarded to the upstream servers in order. A server that
 *     does not answer within the timeout is skipped.
 *   - The first response whose ID and source address match is returned to the
 *     client.
 *   - With no upstream configured, the client receives SERVFAIL.
 *
 * Scope: UDP only, no caching, no DNSSEC, no TCP fallback, no local zones.
 * Queries are handled one at a time.
 */
#include "uinit-net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define RESOLVED_VERSION     "0.2.0"
#define RESOLVED_DEFAULT_IP  "127.0.0.53"
#define RESOLVED_DEFAULT_PORT 53
#define RESOLVED_TIMEOUT_MS  2000
#define DNS_MSG_MAX          4096
#define DNS_HDR_LEN          12
#define DNS_RCODE_SERVFAIL   2
#define DNS_FLAG_QR          0x8000
#define DNS_FLAG_RD          0x0100
#define DNS_FLAG_RA          0x0080

struct resolved {
	char root[UNET_PATH_MAX];
	char upstream_path[UNET_PATH_MAX];
	struct in_addr listen_addr;
	uint16_t listen_port;
	int verbose;
	int fd;
};

static void usage(FILE *out)
{
	fprintf(out,
		"Usage: uinit-resolved [--root DIR] [--listen ADDR[:PORT]] [--check] [-v]\n"
		"                      [--help] [--version]\n"
		"\n"
		"  --root DIR        read upstream servers below DIR (staging/tests)\n"
		"  --listen ADDR     IPv4 address and optional port to serve on\n"
		"                    (default %s:%d)\n"
		"  --check           validate options and upstream config, then exit\n"
		"  -v                log each query and its upstream\n",
		RESOLVED_DEFAULT_IP, RESOLVED_DEFAULT_PORT);
}

/* Parses "ADDR" or "ADDR:PORT". */
static int parse_listen(const char *s, struct in_addr *addr, uint16_t *port)
{
	char host[INET_ADDRSTRLEN + 1];
	const char *colon = strchr(s, ':');
	unsigned long p = RESOLVED_DEFAULT_PORT;

	if (colon) {
		char *end;

		if ((size_t)(colon - s) >= sizeof(host))
			return -EINVAL;
		memcpy(host, s, (size_t)(colon - s));
		host[colon - s] = '\0';
		errno = 0;
		p = strtoul(colon + 1, &end, 10);
		if (errno || end == colon + 1 || *end || p == 0 || p > 65535)
			return -EINVAL;
	} else {
		if (strlen(s) >= sizeof(host))
			return -EINVAL;
		strcpy(host, s);
	}
	if (unet_parse_ipv4(host, addr) < 0)
		return -EINVAL;
	*port = (uint16_t)p;
	return 0;
}

/* Reads upstream servers. A missing file means "none configured". */
static int load_upstream(const char *path, struct in_addr *dns, int max)
{
	static char text[UNET_CONF_MAX];
	size_t len;
	int r = unet_read_file(path, text, sizeof(text), &len);

	if (r == -ENOENT)
		return 0;
	if (r < 0)
		return r;
	return unet_parse_resolv(text, dns, max);
}

static uint16_t be16(const unsigned char *p)
{
	return (uint16_t)((p[0] << 8) | p[1]);
}

/* Sends `query` to one upstream and waits for a matching reply. Returns the
 * reply length, 0 on timeout, or a negative errno. */
static ssize_t forward_one(const struct in_addr *up, const unsigned char *query,
			   size_t qlen, unsigned char *reply, size_t rsize)
{
	struct sockaddr_in sa;
	int fd, rc;
	int64_t deadline = unet_mono_ms() + RESOLVED_TIMEOUT_MS;
	ssize_t ret = 0;

	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(53);
	sa.sin_addr = *up;
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
	    send(fd, query, qlen, 0) < 0) {
		ret = -errno;
		close(fd);
		return ret;
	}

	for (;;) {
		int64_t left = deadline - unet_mono_ms();
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		ssize_t n;

		if (unet_stop_requested) {
			ret = -EINTR;
			break;
		}
		if (left <= 0) {
			ret = 0;
			break;
		}
		rc = poll(&pfd, 1, (int)left);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			ret = -errno;
			break;
		}
		if (!(pfd.revents & POLLIN))
			continue;

		n = recv(fd, reply, rsize, 0);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			ret = -errno;
			break;
		}
		/* Accept only replies that answer our query ID. */
		if ((size_t)n >= DNS_HDR_LEN && be16(reply) == be16(query) &&
		    (be16(reply + 2) & DNS_FLAG_QR)) {
			ret = n;
			break;
		}
	}
	close(fd);
	return ret;
}

/* Builds a SERVFAIL answer that echoes the query header and question. */
static size_t build_servfail(const unsigned char *query, size_t qlen,
			     unsigned char *out, size_t osize)
{
	size_t n = qlen < osize ? qlen : osize;
	uint16_t flags;

	if (n < DNS_HDR_LEN)
		return 0;
	memcpy(out, query, n);
	flags = be16(query + 2);
	flags = (uint16_t)((flags | DNS_FLAG_QR | DNS_FLAG_RA) & ~0x000f);
	flags |= DNS_RCODE_SERVFAIL;
	out[2] = (unsigned char)(flags >> 8);
	out[3] = (unsigned char)flags;
	/* No answers, authorities or additional records in the reply. */
	out[6] = out[7] = out[8] = out[9] = out[10] = out[11] = 0;
	return n;
}

static void handle_query(struct resolved *r, const unsigned char *query,
			 size_t qlen, const struct sockaddr_in *client,
			 socklen_t clen)
{
	static unsigned char reply[DNS_MSG_MAX];
	static struct in_addr upstream[UNET_MAX_DNS];
	unsigned char out[DNS_MSG_MAX];
	size_t olen = 0;
	int nup, i;

	nup = load_upstream(r->upstream_path, upstream, UNET_MAX_DNS);
	if (nup < 0)
		nup = 0;

	for (i = 0; i < nup && !olen; i++) {
		ssize_t n = forward_one(&upstream[i], query, qlen, reply,
					sizeof(reply));
		char a[INET_ADDRSTRLEN];

		inet_ntop(AF_INET, &upstream[i], a, sizeof(a));
		if (n > 0) {
			memcpy(out, reply, (size_t)n);
			olen = (size_t)n;
			if (r->verbose)
				unet_log("answered by %s", a);
		} else if (r->verbose) {
			unet_log("no answer from %s", a);
		}
	}

	if (olen == 0) {
		olen = build_servfail(query, qlen, out, sizeof(out));
		if (r->verbose)
			unet_log("no upstream answered; SERVFAIL");
	}
	if (olen)
		sendto(r->fd, out, olen, 0, (const struct sockaddr *)client, clen);
}

static int serve(struct resolved *r, const char *listen_text)
{
	unsigned char buf[DNS_MSG_MAX];

	unet_install_signal_handlers();

	r->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (r->fd < 0) {
		unet_log("socket: %s", strerror(errno));
		return 1;
	}
	{
		struct sockaddr_in sa;
		int one = 1;

		setsockopt(r->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_port = htons(r->listen_port);
		sa.sin_addr = r->listen_addr;
		if (bind(r->fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
			unet_log("cannot bind %s: %s", listen_text, strerror(errno));
			close(r->fd);
			return 1;
		}
	}

	unet_log("listening on %s", listen_text);

	while (!unet_stop_requested) {
		struct pollfd pfd = { .fd = r->fd, .events = POLLIN };
		struct sockaddr_in client;
		socklen_t clen = sizeof(client);
		ssize_t n;

		if (poll(&pfd, 1, 1000) < 0) {
			if (errno == EINTR)
				continue;
			unet_log("poll: %s", strerror(errno));
			break;
		}
		if (!(pfd.revents & POLLIN))
			continue;

		n = recvfrom(r->fd, buf, sizeof(buf), 0,
			     (struct sockaddr *)&client, &clen);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			unet_log("recvfrom: %s", strerror(errno));
			break;
		}
		if ((size_t)n < DNS_HDR_LEN || (be16(buf + 2) & DNS_FLAG_QR))
			continue;	/* Ignore short packets and stray responses. */
		handle_query(r, buf, (size_t)n, &client, clen);
	}

	close(r->fd);
	unet_log("stopped");
	return 0;
}

int main(int argc, char **argv)
{
	struct resolved r;
	int check = 0;
	int i;

	unet_prog = "uinit-resolved";
	memset(&r, 0, sizeof(r));
	snprintf(r.root, sizeof(r.root), "/");
	inet_pton(AF_INET, RESOLVED_DEFAULT_IP, &r.listen_addr);
	r.listen_port = RESOLVED_DEFAULT_PORT;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
			usage(stdout);
			return 0;
		}
		if (!strcmp(argv[i], "--version")) {
			puts("uinit-resolved " RESOLVED_VERSION);
			return 0;
		}
		if (!strcmp(argv[i], "--check")) {
			check = 1;
		} else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose")) {
			r.verbose = 1;
		} else if (!strcmp(argv[i], "--root") && i + 1 < argc) {
			snprintf(r.root, sizeof(r.root), "%s", argv[++i]);
		} else if (!strcmp(argv[i], "--listen") && i + 1 < argc) {
			if (parse_listen(argv[++i], &r.listen_addr,
					 &r.listen_port) < 0) {
				unet_log("invalid --listen address");
				return UNET_EX_USAGE;
			}
		} else {
			usage(stderr);
			return UNET_EX_USAGE;
		}
	}

	if (unet_join_path(r.upstream_path, sizeof(r.upstream_path), r.root,
			   UNET_UPSTREAM_REL) < 0) {
		unet_log("root path too long");
		return UNET_EX_CONFIG;
	}

	if (check) {
		struct in_addr dns[UNET_MAX_DNS];
		int n = load_upstream(r.upstream_path, dns, UNET_MAX_DNS);

		if (n < 0) {
			unet_log("cannot read %s: %s", r.upstream_path,
				 strerror(-n));
			return UNET_EX_CONFIG;
		}
		printf("upstream servers: %d\n", n);
		return 0;
	}

	char listen_text[INET_ADDRSTRLEN + 8];
	char ip[INET_ADDRSTRLEN];

	inet_ntop(AF_INET, &r.listen_addr, ip, sizeof(ip));
	snprintf(listen_text, sizeof(listen_text), "%s:%u", ip, r.listen_port);
	unet_log("started");
	return serve(&r, listen_text);
}
