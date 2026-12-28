/*
 * uinit-resolved - Urados validating, caching DNS resolver.
 *
 * Listens on a loopback UDP address (default 127.0.0.53:53) and resolves
 * queries through the upstream servers that uinit-netd publishes in
 * run/network/upstream-dns.conf. The upstream list is re-read for every
 * query, so changes made by netd take effect without a restart; a changed
 * upstream set also flushes the cache (answers from a previous network
 * must not be served on a new one). uinit-netd additionally touches
 * run/network/cache-flush to force a flush.
 *
 * Behavior:
 *   - Queries are handled one at a time. Each query is sent to the
 *     upstream servers in order with a fresh random ID and EDNS0, and a
 *     truncated (TC) UDP answer is retried over TCP to the same server.
 *   - Responses are cached by (lowercased qname, qtype, qclass) with TTL
 *     aging and negative caching (NXDOMAIN / NODATA via SOA). Cache size
 *     is bounded (--cache-size, default 1024 entries, 0 disables).
 *   - DNSSEC validation (--dnssec, default opportunistic): queries ask
 *     for DNSSEC records (DO=1) and answer/authority RRsets are validated
 *     by walking the chain of trust from the IANA root anchors
 *     (root-anchor.h) through DS/DNSKEY/RRSIG (RSASHA256/512,
 *     ECDSAP256/384, Ed25519). A cryptographically bogus answer yields
 *     SERVFAIL and is never cached. Unsigned zones (no DS at the parent)
 *     are served without the AD bit. In "validate" mode a signed zone
 *     whose chain cannot be fetched also yields SERVFAIL; in
 *     "opportunistic" mode it is served without AD. Use --dnssec=off for
 *     plain pass-through forwarding.
 *   - With no upstream configured, the client receives SERVFAIL.
 *   - Upstreams may be IPv4 or IPv6. Link-local IPv6 upstreams are reached
 *     through the interface named in their "%scope" suffix. The listen
 *     address may be IPv4 or IPv6 ("ADDR[:PORT]" or "[ADDR]:PORT").
 *
 * Scope: UDP client transport only (upstream TCP fallback included), no
 * NSEC/NSEC3 negative-proof validation (negative answers are cached but
 * served as INSECURE), no DS/DNSKEY client query special-casing beyond
 * normal validation, no DNS-over-TLS/HTTPS.
 */
#include "uinit-net.h"
#include "root-anchor.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern unsigned int if_nametoindex(const char *ifname);

#define RESOLVED_VERSION     "0.4.0"
#define RESOLVED_DEFAULT_IP  "127.0.0.53"
#define RESOLVED_DEFAULT_PORT 53
#define RESOLVED_TIMEOUT_MS  2000
#define RESOLVED_RETRY_MS    700
#define RESOLVED_TCP_TIMEOUT_MS 5000
#define DNS_MSG_MAX          4096
#define DNS_TCP_MAX          65535
#define DNS_HDR_LEN          12
#define DNS_RCODE_SERVFAIL   2
#define DNS_RCODE_FORMERR    1
#define DNS_RCODE_NOTIMP     4
#define DNS_FLAG_QR          0x8000
#define DNS_FLAG_OPCODE      0x7800
#define DNS_FLAG_AA          0x0400
#define DNS_FLAG_TC          0x0200
#define DNS_FLAG_RD          0x0100
#define DNS_FLAG_RA          0x0080
#define DNS_FLAG_AD          0x0020
#define DNS_FLAG_CD          0x0010
#define DNS_FLAG_DO          0x8000
#define DNS_TYPE_A           1
#define DNS_TYPE_NS          2
#define DNS_TYPE_CNAME       5
#define DNS_TYPE_SOA         6
#define DNS_TYPE_PTR         12
#define DNS_TYPE_MX          15
#define DNS_TYPE_TXT         16
#define DNS_TYPE_AAAA        28
#define DNS_TYPE_SRV         33
#define DNS_TYPE_OPT         41
#define DNS_TYPE_DS          43
#define DNS_TYPE_RRSIG       46
#define DNS_TYPE_DNSKEY      48
#define DNS_CLASS_IN         1
#define UPSTREAM_UDP_SIZE    1232
#define CACHE_MAX_DEFAULT    1024
#define CACHE_MAX_LIMIT      8192
#define CACHE_TTL_CAP_S      86400
#define CACHE_NEG_CAP_S      3600
#define MAX_RRS              128
#define MAX_ZONE_CACHE       32
#define MAX_ZONE_KEYS        12
#define DNSKEY_RDATA_MAX     4096
#define CLOCK_SKEW_S         300

enum dnssec_mode {
	DNSSEC_OFF = 0,
	DNSSEC_OPPORTUNISTIC = 1,
	DNSSEC_VALIDATE = 2
};

enum verdict {
	V_INSECURE = 0,
	V_SECURE = 1,
	V_BOGUS = 2,
	V_UNAVAILABLE = 3
};

struct question {
	unsigned char name[256];
	size_t nlen;
	uint16_t qtype;
	uint16_t qclass;
	size_t qend;
	int has_edns;
	uint16_t edns_size;
	uint16_t edns_flags;
	int do_bit;
};

struct zonekey {
	unsigned char *rdata;
	size_t rdlen;
	uint16_t flags;
	uint8_t alg;
	uint16_t keytag;
	EVP_PKEY *pkey;
};

struct zone_entry {
	int used;
	unsigned char zone[256];
	size_t zlen;
	int trust;
	int has_keys;
	struct zonekey keys[MAX_ZONE_KEYS];
	int nkeys;
	int64_t expire_ms;
};

struct cache_entry {
	int used;
	unsigned char name[256];
	size_t nlen;
	uint16_t qtype;
	uint16_t qclass;
	unsigned char *msg;
	size_t len;
	int secure;
	int64_t stored_ms;
	int64_t expire_ms;
};

struct resolved {
	char root[UNET_PATH_MAX];
	char upstream_path[UNET_PATH_MAX];
	char flush_path[UNET_PATH_MAX];
	struct unet_addr listen_addr;
	uint16_t listen_port;
	int verbose;
	int fd;
	enum dnssec_mode dnssec;
	int cache_max;
	struct cache_entry *cache;
	struct zone_entry zones[MAX_ZONE_CACHE];
	struct unet_addr last_upstream[UNET_MAX_DNS];
	int last_nup;
	int have_last_upstream;
	int64_t flush_mtime_ms;
	int warned_unavailable;
};

static uint16_t be16(const unsigned char *p)
{
	return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t be32(const unsigned char *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | p[3];
}

static void put16(unsigned char *p, uint16_t v)
{
	p[0] = (unsigned char)(v >> 8);
	p[1] = (unsigned char)v;
}

static void put32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)(v >> 24);
	p[1] = (unsigned char)(v >> 16);
	p[2] = (unsigned char)(v >> 8);
	p[3] = (unsigned char)v;
}

static uint16_t random_u16(void)
{
	uint16_t v = 0;

	if (getrandom(&v, sizeof(v), 0) == (ssize_t)sizeof(v))
		return v;
	v = (uint16_t)(unet_mono_ms() ^ (getpid() << 8));
	return v ? v : 1;
}

static int skip_name(const unsigned char *msg, size_t len, size_t off,
		     size_t *next)
{
	size_t pos = off, end = 0, jumps = 0;

	for (;;) {
		unsigned char lab;

		if (pos >= len)
			return -1;
		lab = msg[pos];
		if (lab == 0) {
			pos++;
			break;
		}
		if ((lab & 0xc0) == 0xc0) {
			size_t target;

			if (pos + 1 >= len)
				return -1;
			target = ((size_t)(lab & 0x3f) << 8) | msg[pos + 1];
			if (target >= len || target >= pos)
				return -1;
			if (!end)
				end = pos + 2;
			pos = target;
			if (++jumps > 16)
				return -1;
			continue;
		}
		if (lab > 63 || pos + 1 + lab > len)
			return -1;
		pos += 1 + lab;
	}
	*next = end ? end : pos;
	return 0;
}

static int name_at(const unsigned char *msg, size_t len, size_t off,
		   unsigned char *out, size_t outsize, size_t *outlen)
{
	size_t pos = off, o = 0, jumps = 0;

	for (;;) {
		unsigned char lab;

		if (pos >= len)
			return -1;
		lab = msg[pos];
		if (lab == 0) {
			if (o + 1 > outsize)
				return -1;
			out[o++] = 0;
			break;
		}
		if ((lab & 0xc0) == 0xc0) {
			size_t target;

			if (pos + 1 >= len)
				return -1;
			target = ((size_t)(lab & 0x3f) << 8) | msg[pos + 1];
			if (target >= len || target >= pos)
				return -1;
			pos = target;
			if (++jumps > 16)
				return -1;
			continue;
		}
		if (lab > 63 || pos + 1 + lab > len || o + 1 + lab + 1 > outsize)
			return -1;
		out[o++] = lab;
		memcpy(out + o, msg + pos + 1, lab);
		o += lab;
		pos += 1 + lab;
	}
	*outlen = o;
	return 0;
}

static void name_lower(unsigned char *wire, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		if (wire[i] >= 'A' && wire[i] <= 'Z')
			wire[i] = (unsigned char)(wire[i] + 32);
}

static int name_eq_ci(const unsigned char *a, size_t alen,
		      const unsigned char *b, size_t blen)
{
	size_t i;

	if (alen != blen)
		return 0;
	for (i = 0; i < alen; i++) {
		unsigned char ca = a[i], cb = b[i];

		if (ca >= 'A' && ca <= 'Z')
			ca = (unsigned char)(ca + 32);
		if (cb >= 'A' && cb <= 'Z')
			cb = (unsigned char)(cb + 32);
		if (ca != cb)
			return 0;
	}
	return 1;
}

static size_t label_offset(const unsigned char *wire, size_t len, int idx)
{
	size_t pos = 0;
	int cur = 0;

	while (pos < len && wire[pos] != 0) {
		if (cur == idx)
			return pos;
		pos += 1 + wire[pos];
		cur++;
	}
	return pos;
}

static int count_labels(const unsigned char *wire, size_t len)
{
	size_t pos = 0;
	int n = 0;

	while (pos < len && wire[pos] != 0) {
		pos += 1 + wire[pos];
		n++;
	}
	return n;
}

static int name_has_suffix(const unsigned char *child, size_t clen,
			   const unsigned char *parent, size_t plen)
{
	size_t off;

	if (plen == 1)
		return 1;
	if (count_labels(parent, plen) > count_labels(child, clen))
		return 0;
	off = label_offset(child, clen,
			   count_labels(child, clen) - count_labels(parent, plen));
	return name_eq_ci(child + off, clen - off, parent, plen);
}

static size_t parent_name(const unsigned char *wire, size_t len,
			  unsigned char *out)
{
	size_t off;

	if (len <= 1 || wire[0] == 0) {
		out[0] = 0;
		return 1;
	}
	off = 1 + wire[0];
	memcpy(out, wire + off, len - off);
	return len - off;
}

static void name_to_str(const unsigned char *wire, size_t len, char *buf,
			size_t size)
{
	size_t o = 0, pos = 0;

	if (size == 0)
		return;
	buf[0] = '\0';
	if (len == 1) {
		snprintf(buf, size, ".");
		return;
	}
	while (pos < len && wire[pos] != 0) {
		unsigned char lab = wire[pos++];
		unsigned char i;

		if (o && o + 1 < size)
			buf[o++] = '.';
		for (i = 0; i < lab && pos < len; i++, pos++) {
			unsigned char c = wire[pos];

			if (c > 32 && c < 127 && c != '.' && c != '\\') {
				if (o + 1 < size)
					buf[o++] = (char)c;
			} else {
				if (o + 4 < size)
					o += (size_t)snprintf(buf + o, size - o,
							      "\\%03u", c);
			}
		}
	}
	buf[o < size ? o : size - 1] = '\0';
}

/* ------------------------------------------------------------------ */
/* Wire parsing                                                        */
/* ------------------------------------------------------------------ */

static int parse_question(const unsigned char *msg, size_t len,
			  struct question *q)
{
	uint16_t qd, an, ns, ar;
	size_t pos, next;

	memset(q, 0, sizeof(*q));
	if (len < DNS_HDR_LEN)
		return -1;
	qd = be16(msg + 4);
	an = be16(msg + 6);
	ns = be16(msg + 8);
	ar = be16(msg + 10);
	if (qd != 1 || an || ns)
		return -1;
	if (name_at(msg, len, DNS_HDR_LEN, q->name, sizeof(q->name), &q->nlen) < 0)
		return -1;
	if (skip_name(msg, len, DNS_HDR_LEN, &next) < 0)
		return -1;
	if (next + 4 > len)
		return -1;
	q->qtype = be16(msg + next);
	q->qclass = be16(msg + next + 2);
	q->qend = next + 4;
	pos = q->qend;
	if (ar > 1)
		return -1;
	if (ar == 1) {
		uint16_t type, klass, rdlen;
		size_t n2;

		if (skip_name(msg, len, pos, &n2) < 0 || n2 + 10 > len)
			return -1;
		type = be16(msg + n2);
		klass = be16(msg + n2 + 2);
		rdlen = be16(msg + n2 + 8);
		if (type != DNS_TYPE_OPT || n2 + 10 + rdlen != len)
			return -1;
		q->has_edns = 1;
		q->edns_size = klass;
		/* OPT TTL: ext-rcode(8) | version(8) | flags(16) at n2+4;
		 * the flags (incl. DO) are the low 16 bits at n2+6. */
		q->edns_flags = be16(msg + n2 + 6);
		q->do_bit = (q->edns_flags & DNS_FLAG_DO) != 0;
	}
	return 0;
}

struct rr_ref {
	unsigned char owner[256];
	size_t olen;
	uint16_t type;
	uint16_t class_;
	uint32_t ttl;
	const unsigned char *rdata;
	size_t rdlen;
	size_t rr_start;	/* offset of owner field */
	size_t rr_end;		/* offset just past rdata */
	int section;		/* 0 answer, 1 authority, 2 additional */
};

static int parse_rrs(const unsigned char *msg, size_t len,
		     struct rr_ref *rrs, int max, int *out_n, int *out_opt_idx)
{
	uint16_t counts[3];
	uint16_t qd, i2;
	size_t pos = DNS_HDR_LEN, next;
	int s, i, n = 0;

	if (len < DNS_HDR_LEN)
		return -1;
	qd = be16(msg + 4);
	counts[0] = be16(msg + 6);
	counts[1] = be16(msg + 8);
	counts[2] = be16(msg + 10);
	for (i2 = 0; i2 < qd; i2++) {
		if (skip_name(msg, len, pos, &next) < 0)
			return -1;
		pos = next;
		if (pos + 4 > len)
			return -1;
		pos += 4;
	}
	for (s = 0; s < 3; s++) {
		for (i = 0; i < counts[s]; i++) {
			struct rr_ref *rr;
			uint16_t rdlen;

			if (n >= max)
				return -1;
			rr = &rrs[n];
			memset(rr, 0, sizeof(*rr));
			rr->section = s;
			rr->rr_start = pos;
			if (name_at(msg, len, pos, rr->owner, sizeof(rr->owner),
				    &rr->olen) < 0)
				return -1;
			if (skip_name(msg, len, pos, &next) < 0)
				return -1;
			pos = next;
			if (pos + 10 > len)
				return -1;
			rr->type = be16(msg + pos);
			rr->class_ = be16(msg + pos + 2);
			rr->ttl = be32(msg + pos + 4);
			rdlen = be16(msg + pos + 8);
			pos += 10;
			if (pos + rdlen > len)
				return -1;
			rr->rdata = msg + pos;
			rr->rdlen = rdlen;
			pos += rdlen;
			rr->rr_end = pos;
			n++;
		}
	}
	if (pos != len)
		return -1;
	*out_n = n;
	*out_opt_idx = -1;
	for (i = 0; i < n; i++)
		if (rrs[i].type == DNS_TYPE_OPT && rrs[i].section == 2) {
			if (*out_opt_idx >= 0)
				return -1;
			*out_opt_idx = i;
		}
	return 0;
}

/* Builds the upstream query: fresh ID, RD always set, CD copied, DO set
 * when validating, plus an EDNS0 OPT advertising UPSTREAM_UDP_SIZE.
 * Returns length or 0. */
static size_t build_upstream_query(const unsigned char *query, size_t qlen,
				   const struct question *q, int want_dnssec,
				   unsigned char *out, size_t outsize)
{
	size_t need = q->qend + 11;
	uint16_t flags;

	(void)qlen;
	if (need > outsize)
		return 0;
	memset(out, 0, need);
	memcpy(out + DNS_HDR_LEN, query + DNS_HDR_LEN, q->qend - DNS_HDR_LEN);
	flags = be16(query + 2);
	flags = (uint16_t)((flags & DNS_FLAG_OPCODE) | DNS_FLAG_RD |
			   (flags & DNS_FLAG_CD));
	put16(out, random_u16());
	put16(out + 2, flags);
	put16(out + 4, 1);
	put16(out + 6, 0);
	put16(out + 8, 0);
	put16(out + 10, 1);
	out[q->qend] = 0;
	put16(out + q->qend + 1, DNS_TYPE_OPT);
	put16(out + q->qend + 3, UPSTREAM_UDP_SIZE);
	/* OPT TTL: ext-rcode(8) | version(8) | flags(16); DO is in flags. */
	put16(out + q->qend + 5, 0);
	put16(out + q->qend + 7, want_dnssec ? DNS_FLAG_DO : 0);
	put16(out + q->qend + 9, 0);
	return need;
}

/* Builds an error reply (SERVFAIL/FORMERR/NOTIMP) echoing the question. */
static size_t build_error(const unsigned char *query, size_t qlen,
			  const struct question *q, uint16_t rcode,
			  unsigned char *out, size_t outsize)
{
	size_t qlen2 = q ? q->qend : (qlen < outsize ? qlen : outsize);
	uint16_t flags;

	if (qlen2 < DNS_HDR_LEN || qlen2 > outsize)
		return 0;
	memcpy(out, query, qlen2);
	flags = be16(query + 2);
	flags = (uint16_t)((flags | DNS_FLAG_QR | DNS_FLAG_RA) & ~DNS_FLAG_AD);
	flags = (uint16_t)((flags & ~0x000f) | rcode);
	put16(out + 2, flags);
	put16(out + 6, 0);
	put16(out + 8, 0);
	put16(out + 10, 0);
	if (!q)
		put16(out + 4, 0);
	return qlen2;
}

/* ------------------------------------------------------------------ */
/* Cache                                                               */
/* ------------------------------------------------------------------ */

static void cache_flush(struct resolved *r)
{
	int i;

	if (!r->cache)
		return;
	for (i = 0; i < r->cache_max; i++) {
		free(r->cache[i].msg);
		r->cache[i].msg = NULL;
		r->cache[i].used = 0;
	}
}

static void cache_purge_expired(struct resolved *r)
{
	int i;
	int64_t now = unet_mono_ms();

	if (!r->cache)
		return;
	for (i = 0; i < r->cache_max; i++) {
		if (r->cache[i].used && r->cache[i].expire_ms <= now) {
			free(r->cache[i].msg);
			r->cache[i].msg = NULL;
			r->cache[i].used = 0;
		}
	}
}

static struct cache_entry *cache_find(struct resolved *r,
				      const unsigned char *name, size_t nlen,
				      uint16_t qtype, uint16_t qclass)
{
	int i;

	if (!r->cache)
		return NULL;
	for (i = 0; i < r->cache_max; i++) {
		struct cache_entry *e = &r->cache[i];

		if (e->used && e->nlen == nlen && e->qtype == qtype &&
		    e->qclass == qclass && !memcmp(e->name, name, nlen))
			return e;
	}
	return NULL;
}

/* Computes cache TTL for a response: minimum TTL over answer-section
 * RRs (excluding OPT), capped; for NXDOMAIN/NODATA the SOA minimum
 * (capped). Returns 0 when the response must not be cached. */
static uint32_t cache_ttl_for(const unsigned char *msg, size_t len,
			      const struct rr_ref *rrs, int nrr,
			      int opt_idx)
{
	uint16_t flags = be16(msg + 2);
	uint16_t rcode = flags & 0x000f;
	int i, have_ans = 0;
	uint32_t best = 0xffffffffu;

	if (rcode == 0 || rcode == 3) {
		for (i = 0; i < nrr; i++) {
			if (rrs[i].section != 0 || i == opt_idx)
				continue;
			if (!have_ans || rrs[i].ttl < best)
				best = rrs[i].ttl;
			have_ans = 1;
		}
		if (have_ans) {
			if (best == 0)
				return 0;
			return best > CACHE_TTL_CAP_S ? CACHE_TTL_CAP_S : best;
		}
		/* Negative answer: SOA in authority, TTL = min(SOA TTL, MINIMUM). */
		for (i = 0; i < nrr; i++) {
			if (rrs[i].section == 1 && rrs[i].type == DNS_TYPE_SOA &&
			    rrs[i].rdlen >= 22) {
				size_t soa_end = rrs[i].rr_start;

				if (skip_name(msg, len, (size_t)(rrs[i].rdata - msg),
					      &soa_end) < 0)
					continue;
				if (skip_name(msg, len, soa_end, &soa_end) < 0)
					continue;
				if (soa_end + 20 > rrs[i].rr_end)
					continue;
				{
					uint32_t minimum = be32(msg + soa_end + 16);
					uint32_t t = rrs[i].ttl < minimum ?
						       rrs[i].ttl : minimum;

					if (t > CACHE_NEG_CAP_S)
						t = CACHE_NEG_CAP_S;
					return t;
				}
			}
		}
	}
	return 0;
}

/* Stores a copy of msg (OPT removed by caller contract: opt_idx names the
 * OPT RR to strip, or -1). Returns 1 when stored. */
static int cache_store(struct resolved *r, const unsigned char *name,
		       size_t nlen, uint16_t qtype, uint16_t qclass,
		       const unsigned char *msg, size_t len, int opt_idx,
		       const struct rr_ref *rrs, int nrr, int secure)
{
	uint32_t ttl;
	struct cache_entry *e;
	int i, slot = -1;
	int64_t now;

	if (!r->cache || r->cache_max <= 0)
		return 0;
	ttl = cache_ttl_for(msg, len, rrs, nrr, opt_idx);
	if (ttl == 0)
		return 0;
	e = cache_find(r, name, nlen, qtype, qclass);
	if (!e) {
		for (i = 0; i < r->cache_max; i++)
			if (!r->cache[i].used) {
				slot = i;
				break;
			}
		if (slot < 0) {
			/* Evict the entry expiring soonest. */
			int64_t best = INT64_MAX;

			for (i = 0; i < r->cache_max; i++) {
				if (r->cache[i].used &&
				    r->cache[i].expire_ms < best) {
					best = r->cache[i].expire_ms;
					slot = i;
				}
			}
		}
		if (slot < 0)
			return 0;
		e = &r->cache[slot];
		free(e->msg);
		e->msg = NULL;
		memset(e, 0, sizeof(*e));
		e->used = 1;
		memcpy(e->name, name, nlen);
		e->nlen = nlen;
		e->qtype = qtype;
		e->qclass = qclass;
	} else {
		free(e->msg);
		e->msg = NULL;
	}
	{
		size_t storelen = len;
		unsigned char *copy;

		if (opt_idx >= 0) {
			size_t os = rrs[opt_idx].rr_start, oe = rrs[opt_idx].rr_end;

			storelen = len - (oe - os);
			copy = malloc(storelen ? storelen : 1);
			if (!copy)
				return 0;
			memcpy(copy, msg, os);
			memcpy(copy + os, msg + oe, len - oe);
			put16(copy + 10, (uint16_t)(be16(copy + 10) - 1));
		} else {
			copy = malloc(len);
			if (!copy)
				return 0;
			memcpy(copy, msg, len);
		}
		e->msg = copy;
		e->len = storelen;
	}
	e->secure = secure;
	now = unet_mono_ms();
	e->stored_ms = now;
	e->expire_ms = now + (int64_t)ttl * 1000;
	return 1;
}

/* Builds a client reply from a cache entry with aged TTLs. Returns length
 * or 0. Client EDNS is re-added by the caller when requested. */
static size_t cache_reply(struct cache_entry *e, uint16_t id, uint16_t qflags,
			  const struct question *q,
			  unsigned char *out, size_t outsize)
{
	struct rr_ref rrs[MAX_RRS];
	int nrr, opt_idx, i;
	uint32_t age_s;
	size_t pos;
	uint16_t flags;

	if (e->len > outsize)
		return 0;
	memcpy(out, e->msg, e->len);
	if (parse_rrs(out, e->len, rrs, MAX_RRS, &nrr, &opt_idx) < 0)
		return 0;
	age_s = (uint32_t)((unet_mono_ms() - e->stored_ms) / 1000);
	pos = DNS_HDR_LEN;
	if (skip_name(out, e->len, pos, &pos) < 0)
		return 0;
	pos += 4;
	for (i = 0; i < nrr; i++) {
		size_t hdr = 0;
		uint32_t aged;

		if (rrs[i].type == DNS_TYPE_OPT)
			continue;
		if (skip_name(out, e->len, rrs[i].rr_start, &hdr) < 0)
			return 0;
		aged = rrs[i].ttl > age_s ? rrs[i].ttl - age_s : 0;
		put32(out + hdr + 4, aged);
	}
	flags = be16(out + 2);
	/* RA always; RD copied from the client query; AD only when the
	 * cached answer was validated secure and the client asked (DO). */
	flags = (uint16_t)(flags | DNS_FLAG_RA);
	if (qflags & DNS_FLAG_RD)
		flags |= DNS_FLAG_RD;
	else
		flags = (uint16_t)(flags & ~DNS_FLAG_RD);
	if (e->secure && q->do_bit)
		flags |= DNS_FLAG_AD;
	else
		flags = (uint16_t)(flags & ~DNS_FLAG_AD);
	if (qflags & DNS_FLAG_CD)
		flags |= DNS_FLAG_CD;
	else
		flags = (uint16_t)(flags & ~DNS_FLAG_CD);
	put16(out, id);
	put16(out + 2, flags);
	return e->len;
}

/* ------------------------------------------------------------------ */
/* Upstream transport                                                  */
/* ------------------------------------------------------------------ */

static int upstream_connect(const struct unet_addr *up, int stream)
{
	int fd, fam = up->family == AF_INET6 ? AF_INET6 : AF_INET;

	fd = socket(fam, (stream ? SOCK_STREAM : SOCK_DGRAM) | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;
	if (stream) {
		int fl = fcntl(fd, F_GETFL, 0);

		if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
			int e = -errno;

			close(fd);
			return e;
		}
	}
	if (up->family == AF_INET6) {
		struct sockaddr_in6 sa;

		memset(&sa, 0, sizeof(sa));
		sa.sin6_family = AF_INET6;
		sa.sin6_port = htons(53);
		sa.sin6_addr = up->addr.v6;
		if (up->scope[0])
			sa.sin6_scope_id = (uint32_t)if_nametoindex(up->scope);
		if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 &&
		    errno != EINPROGRESS) {
			int e = -errno;

			close(fd);
			return e;
		}
	} else {
		struct sockaddr_in sa;

		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_port = htons(53);
		sa.sin_addr = up->addr.v4;
		if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 &&
		    errno != EINPROGRESS) {
			int e = -errno;

			close(fd);
			return e;
		}
	}
	return fd;
}

/* Waits for a non-blocking connect to finish. 0 or -errno. */
static int connect_wait(int fd, int64_t deadline_ms)
{
	for (;;) {
		int64_t left = deadline_ms - unet_mono_ms();
		struct pollfd pfd = { .fd = fd, .events = POLLOUT };
		int err = 0;
		socklen_t elen = sizeof(err);

		if (left <= 0)
			return -ETIMEDOUT;
		if (poll(&pfd, 1, (int)left) < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0)
			return -errno;
		return err ? -err : 0;
	}
}

static int send_all(int fd, const unsigned char *buf, size_t len,
		    int64_t deadline_ms)
{
	size_t off = 0;

	while (off < len) {
		int64_t left = deadline_ms - unet_mono_ms();
		struct pollfd pfd = { .fd = fd, .events = POLLOUT };
		ssize_t w;

		if (left <= 0)
			return -ETIMEDOUT;
		if (poll(&pfd, 1, (int)left) < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		w = send(fd, buf + off, len - off, 0);
		if (w < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return -errno;
		}
		off += (size_t)w;
	}
	return 0;
}

static ssize_t recv_exact(int fd, unsigned char *buf, size_t len,
			  int64_t deadline_ms)
{
	size_t off = 0;

	while (off < len) {
		int64_t left = deadline_ms - unet_mono_ms();
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		ssize_t n;

		if (left <= 0)
			return -ETIMEDOUT;
		if (poll(&pfd, 1, (int)left) < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (!(pfd.revents & POLLIN))
			continue;
		n = recv(fd, buf + off, len - off, 0);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			return -errno;
		}
		if (n == 0)
			return -ECONNRESET;
		off += (size_t)n;
	}
	return (ssize_t)off;
}

/* TCP fallback for one upstream. Returns reply length, 0 on timeout, or
 * a negative errno. */
static ssize_t forward_tcp(const struct unet_addr *up,
			   const unsigned char *query, size_t qlen,
			   unsigned char *reply, size_t rsize)
{
	unsigned char lenbuf[2];
	int64_t deadline = unet_mono_ms() + RESOLVED_TCP_TIMEOUT_MS;
	ssize_t ret = -ETIMEDOUT;
	uint16_t want_len;
	int fd, r;

	fd = upstream_connect(up, 1);
	if (fd < 0)
		return fd;
	r = connect_wait(fd, deadline);
	if (r < 0)
		goto out;
	put16(lenbuf, (uint16_t)qlen);
	r = send_all(fd, lenbuf, 2, deadline);
	if (r == 0)
		r = send_all(fd, query, qlen, deadline);
	if (r < 0)
		goto out;
	if (recv_exact(fd, lenbuf, 2, deadline) < 0)
		goto out;
	want_len = be16(lenbuf);
	if (want_len < DNS_HDR_LEN || (size_t)want_len > rsize)
		goto out;
	if (recv_exact(fd, reply, want_len, deadline) < 0)
		goto out;
	if (be16(reply) != be16(query) || !(be16(reply + 2) & DNS_FLAG_QR))
		goto out;
	ret = (ssize_t)want_len;
out:
	close(fd);
	return ret;
}

/* Sends `query` to one upstream over UDP and waits for a matching reply.
 * Retries once after RESOLVED_RETRY_MS. Returns reply length, 0 on
 * timeout, or a negative errno. */
static ssize_t forward_udp(const struct unet_addr *up,
			   const unsigned char *query, size_t qlen,
			   unsigned char *reply, size_t rsize,
			   int64_t deadline_ms)
{
	int fd, attempt;
	ssize_t ret = 0;

	fd = upstream_connect(up, 0);
	if (fd < 0)
		return fd;
	for (attempt = 0; attempt < 2; attempt++) {
		int64_t step_deadline = unet_mono_ms() + RESOLVED_RETRY_MS;

		if (step_deadline > deadline_ms)
			step_deadline = deadline_ms;
		if (send(fd, query, qlen, 0) < 0) {
			if (errno == EINTR)
				continue;
			ret = -errno;
			break;
		}
		ret = 0;
		for (;;) {
			int64_t left = step_deadline - unet_mono_ms();
			struct pollfd pfd = { .fd = fd, .events = POLLIN };
			ssize_t n;

			if (unet_stop_requested) {
				ret = -EINTR;
				break;
			}
			if (left <= 0)
				break;
			if (poll(&pfd, 1, (int)left) < 0) {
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
			if ((size_t)n >= DNS_HDR_LEN &&
			    be16(reply) == be16(query) &&
			    (be16(reply + 2) & DNS_FLAG_QR)) {
				ret = n;
				break;
			}
		}
		if (ret != 0 || unet_mono_ms() >= deadline_ms)
			break;
	}
	close(fd);
	return ret;
}

/* Reads upstream servers. A missing file means "none configured". */
static int load_upstream(const char *path, struct unet_addr *dns, int max)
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

static int upstream_same(const struct unet_addr *a, const struct unet_addr *b)
{
	if (a->family != b->family || strcmp(a->scope, b->scope) != 0)
		return 0;
	if (a->family == AF_INET6)
		return memcmp(&a->addr.v6, &b->addr.v6, sizeof(a->addr.v6)) == 0;
	return memcmp(&a->addr.v4, &b->addr.v4, sizeof(a->addr.v4)) == 0;
}

/* Re-reads the upstream list; on change, flushes cache and zone trust. */
static int refresh_upstream(struct resolved *r, struct unet_addr *dns, int max)
{
	int n = load_upstream(r->upstream_path, dns, max);
	int changed = 0, i;

	if (n < 0)
		n = 0;
	if (!r->have_last_upstream) {
		changed = 0;
	} else if (n != r->last_nup) {
		changed = 1;
	} else {
		for (i = 0; i < n; i++)
			if (!upstream_same(&dns[i], &r->last_upstream[i]))
				changed = 1;
	}
	if (changed) {
		cache_flush(r);
		for (i = 0; i < MAX_ZONE_CACHE; i++) {
			struct zone_entry *z = &r->zones[i];
			int k;

			for (k = 0; k < z->nkeys; k++) {
				free(z->keys[k].rdata);
				if (z->keys[k].pkey)
					EVP_PKEY_free(z->keys[k].pkey);
			}
			memset(z, 0, sizeof(*z));
		}
		if (r->verbose)
			unet_log("upstream set changed; cache flushed");
	}
	memcpy(r->last_upstream, dns, sizeof(struct unet_addr) * (size_t)n);
	r->last_nup = n;
	r->have_last_upstream = 1;
	return n;
}

/* Polls the cache-flush file written by uinit-netd. */
static void check_flush_file(struct resolved *r)
{
	struct stat st;
	int64_t mt;

	if (stat(r->flush_path, &st) < 0)
		return;
	mt = (int64_t)st.st_mtime * 1000 + st.st_mtim.tv_nsec / 1000000;
	if (r->flush_mtime_ms && mt != r->flush_mtime_ms) {
		cache_flush(r);
		if (r->verbose)
			unet_log("cache flush requested by netd");
	}
	r->flush_mtime_ms = mt;
}

/* ------------------------------------------------------------------ */
/* DNSSEC validation                                                   */
/* ------------------------------------------------------------------ */

static uint16_t dnskey_tag(const unsigned char *rdata, size_t rdlen)
{
	uint32_t acc = 0;
	size_t i;

	for (i = 0; i < rdlen; i++)
		acc += (i % 2 == 0) ? ((uint32_t)rdata[i] << 8) : rdata[i];
	acc += (acc >> 16) & 0xFFFF;
	return (uint16_t)(acc & 0xFFFF);
}

static const EVP_MD *alg_digest(uint8_t alg)
{
	switch (alg) {
	case 5:		/* RSASHA1 */
	case 7:		/* RSASHA1-NSEC3-SHA1 */
		return EVP_sha1();
	case 8:		/* RSASHA256 */
	case 13:	/* ECDSAP256SHA256 */
		return EVP_sha256();
	case 10:	/* RSASHA512 */
	case 14:	/* ECDSAP384SHA384 */
		return EVP_sha512();
	default:
		return NULL;
	}
}

/* Parses an RSA DNSKEY public key (RFC 3110) into an EVP_PKEY. */
static EVP_PKEY *import_rsa(const unsigned char *pub, size_t publen)
{
	unsigned int elen;
	BIGNUM *e = NULL, *n = NULL;
	OSSL_PARAM_BLD *bld = NULL;
	OSSL_PARAM *params = NULL;
	EVP_PKEY_CTX *ctx = NULL;
	EVP_PKEY *pkey = NULL;

	if (publen < 3)
		return NULL;
	elen = pub[0];
	if (elen == 0) {
		if (publen < 3 + 2)
			return NULL;
		elen = ((unsigned int)pub[1] << 8) | pub[2];
		pub += 3;
		publen -= 3;
	} else {
		pub += 1;
		publen -= 1;
	}
	if (elen == 0 || elen >= publen)
		return NULL;
	e = BN_bin2bn(pub, elen, NULL);
	n = BN_bin2bn(pub + elen, publen - elen, NULL);
	bld = OSSL_PARAM_BLD_new();
	ctx = EVP_PKEY_CTX_new_from_name(NULL, "RSA", NULL);
	if (!e || !n || !bld || !ctx)
		goto out;
	if (OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_RSA_N, n) != 1 ||
	    OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_RSA_E, e) != 1)
		goto out;
	params = OSSL_PARAM_BLD_to_param(bld);
	if (!params || EVP_PKEY_fromdata_init(ctx) != 1 ||
	    EVP_PKEY_fromdata(ctx, &pkey, EVP_PKEY_PUBLIC_KEY, params) != 1)
		pkey = NULL;
out:
	if (e)
		BN_free(e);
	if (n)
		BN_free(n);
	if (bld)
		OSSL_PARAM_BLD_free(bld);
	if (params)
		OSSL_PARAM_free(params);
	if (ctx)
		EVP_PKEY_CTX_free(ctx);
	return pkey;
}

static EVP_PKEY *import_ec(uint8_t alg, const unsigned char *pub, size_t publen)
{
	const char *group = alg == 13 ? "P-256" : "P-384";
	/* RFC 6605: the DNSKEY public key is bare X||Y (no 0x04 prefix). */
	size_t want = alg == 13 ? 64 : 96;
	OSSL_PARAM_BLD *bld = NULL;
	OSSL_PARAM *params = NULL;
	EVP_PKEY_CTX *ctx = NULL;
	EVP_PKEY *pkey = NULL;
	unsigned char pt[97];

	if (publen != want)
		return NULL;
	pt[0] = 0x04;
	memcpy(pt + 1, pub, publen);
	bld = OSSL_PARAM_BLD_new();
	ctx = EVP_PKEY_CTX_new_from_name(NULL, "EC", NULL);
	if (!bld || !ctx)
		goto out;
	if (OSSL_PARAM_BLD_push_utf8_string(bld, OSSL_PKEY_PARAM_GROUP_NAME,
					   group, 0) != 1 ||
	    OSSL_PARAM_BLD_push_octet_string(bld, OSSL_PKEY_PARAM_PUB_KEY,
					     pt, publen + 1) != 1)
		goto out;
	params = OSSL_PARAM_BLD_to_param(bld);
	if (!params || EVP_PKEY_fromdata_init(ctx) != 1 ||
	    EVP_PKEY_fromdata(ctx, &pkey, EVP_PKEY_PUBLIC_KEY, params) != 1)
		pkey = NULL;
out:
	if (bld)
		OSSL_PARAM_BLD_free(bld);
	if (params)
		OSSL_PARAM_free(params);
	if (ctx)
		EVP_PKEY_CTX_free(ctx);
	return pkey;
}

static EVP_PKEY *import_key(const unsigned char *rdata, size_t rdlen)
{
	uint8_t alg;
	const unsigned char *pub;
	size_t publen;

	if (rdlen < 5)
		return NULL;
	alg = rdata[3];
	pub = rdata + 4;
	publen = rdlen - 4;
	switch (alg) {
	case 5:
	case 7:
	case 8:
	case 10:
		return import_rsa(pub, publen);
	case 13:
	case 14:
		return import_ec(alg, pub, publen);
	case 15:
		if (publen != 32)
			return NULL;
		return EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL,
						   pub, publen);
	default:
		return NULL;
	}
}

/* Serializes an RR in canonical form (RFC 4034 3.1.8.1): owner lowercased
 * uncompressed (with wildcard reconstruction from the RRSIG label count),
 * type/class/original TTL, and RDATA with domain names in uncompressed
 * lowercase form where the type embeds names. The RDLENGTH field carries
 * the canonical RDATA length, which can differ from the wire length for
 * name-bearing types. */
static int canon_rr(const unsigned char *msg, size_t len, const struct rr_ref *rr,
		    uint32_t orig_ttl, int labels, unsigned char *out,
		    size_t outsize, size_t *outlen)
{
	size_t o = 0;
	const unsigned char *rd = rr->rdata;
	size_t hdr_off;
	int owner_labels;

	owner_labels = count_labels(rr->owner, rr->olen);
	if (labels > 0 && labels < owner_labels) {
		size_t off = label_offset(rr->owner, rr->olen,
					  owner_labels - labels);

		if (rr->olen - off + 2 > outsize)
			return -1;
		out[0] = 1;
		out[1] = '*';
		memcpy(out + 2, rr->owner + off, rr->olen - off);
		name_lower(out, rr->olen - off + 2);
		o = rr->olen - off + 2;
	} else {
		if (rr->olen > outsize)
			return -1;
		memcpy(out, rr->owner, rr->olen);
		name_lower(out, rr->olen);
		o = rr->olen;
	}
	if (o + 10 > outsize)
		return -1;
	hdr_off = o;
	put16(out + o, rr->type);
	put16(out + o + 2, rr->class_);
	put32(out + o + 4, orig_ttl);
	put16(out + o + 8, 0);	/* patched with canonical length below */
	o += 10;
	if (o + rr->rdlen > outsize)
		return -1;
	if (rr->type == DNS_TYPE_NS || rr->type == DNS_TYPE_CNAME ||
	    rr->type == DNS_TYPE_PTR) {
		unsigned char nm[256];
		size_t nl;

		if (name_at(msg, len, (size_t)(rd - msg), nm, sizeof(nm), &nl) < 0)
			return -1;
		name_lower(nm, nl);
		if (o + nl > outsize)
			return -1;
		memcpy(out + o, nm, nl);
		o += nl;
	} else if (rr->type == DNS_TYPE_MX || rr->type == DNS_TYPE_SRV) {
		size_t hdrlen = rr->type == DNS_TYPE_MX ? 2 : 6;
		unsigned char nm[256];
		size_t nl;

		if (rr->rdlen < hdrlen)
			return -1;
		memcpy(out + o, rd, hdrlen);
		o += hdrlen;
		if (name_at(msg, len, (size_t)(rd - msg) + hdrlen, nm,
			    sizeof(nm), &nl) < 0)
			return -1;
		name_lower(nm, nl);
		if (o + nl > outsize)
			return -1;
		memcpy(out + o, nm, nl);
		o += nl;
	} else if (rr->type == DNS_TYPE_SOA) {
		unsigned char nm[256];
		size_t nl, pos;

		if (name_at(msg, len, (size_t)(rd - msg), nm, sizeof(nm), &nl) < 0)
			return -1;
		name_lower(nm, nl);
		if (o + nl > outsize)
			return -1;
		memcpy(out + o, nm, nl);
		o += nl;
		pos = (size_t)(rd - msg);
		if (skip_name(msg, len, pos, &pos) < 0)
			return -1;
		if (name_at(msg, len, pos, nm, sizeof(nm), &nl) < 0)
			return -1;
		name_lower(nm, nl);
		if (o + nl > outsize)
			return -1;
		memcpy(out + o, nm, nl);
		o += nl;
		pos = 0;
		if (skip_name(msg, len, (size_t)(rd - msg), &pos) < 0)
			return -1;
		if (skip_name(msg, len, pos, &pos) < 0)
			return -1;
		if (pos + 20 > rr->rr_end)
			return -1;
		if (o + 20 > outsize)
			return -1;
		memcpy(out + o, msg + pos, 20);
		o += 20;
	} else {
		memcpy(out + o, rd, rr->rdlen);
		o += rr->rdlen;
	}
	put16(out + hdr_off + 8, (uint16_t)(o - hdr_off - 10));
	*outlen = o;
	return 0;
}

/* Compares two canonical RR blocks by their RDATA (RFC 4034 3.1.8.1:
 * sort by RDATA as an unsigned leftmost byte string). */
static int canon_cmp(const unsigned char *a, size_t alen,
		     const unsigned char *b, size_t blen)
{
	size_t ah = 0, bh = 0;
	size_t ar, br, n;
	int c;

	while (ah + 1 < alen && a[ah] != 0)
		ah += 1 + a[ah];
	ah++;
	while (bh + 1 < blen && b[bh] != 0)
		bh += 1 + b[bh];
	bh++;
	ar = alen - (ah + 10);
	br = blen - (bh + 10);
	n = ar < br ? ar : br;
	c = memcmp(a + ah + 10, b + bh + 10, n);
	if (c)
		return c;
	if (ar == br)
		return 0;
	return ar < br ? -1 : 1;
}

/* Verifies one RRSIG over an RRset. sig_rr points at the RRSIG record;
 * set members are the RRs with matching owner/type/class.
 * RRSIG RDATA: type-covered(2) alg(1) labels(1) orig-TTL(4)
 * expiration(4) inception(4) keytag(2) signer-name signature. */
static int verify_rrset_sig(EVP_PKEY *pkey, const unsigned char *msg,
			    size_t len, const struct rr_ref *sig_rr,
			    const struct rr_ref *set, int nset)
{
	static unsigned char canon[DNS_MSG_MAX];
	unsigned char *signed_data = NULL;
	unsigned char **blocks = NULL;
	size_t *blens = NULL;
	size_t sdl = 0, cap = 0, siglen;
	uint32_t orig_ttl;
	uint8_t labels, alg;
	int ok = 0, i, j;
	size_t signer_off, sig_off;

	if (sig_rr->rdlen < 18 || nset <= 0)
		return 0;
	alg = sig_rr->rdata[2];
	labels = sig_rr->rdata[3];
	orig_ttl = be32(sig_rr->rdata + 4);
	signer_off = (size_t)(sig_rr->rdata - msg) + 18;
	if (skip_name(msg, len, signer_off, &sig_off) < 0)
		return 0;
	if (sig_off > sig_rr->rr_end)
		return 0;
	siglen = sig_rr->rr_end - sig_off;
	blocks = calloc((size_t)nset, sizeof(*blocks));
	blens = calloc((size_t)nset, sizeof(*blens));
	if (!blocks || !blens)
		goto done;
	for (i = 0; i < nset; i++) {
		if (canon_rr(msg, len, &set[i], orig_ttl, labels, canon,
			     sizeof(canon), &blens[i]) < 0)
			goto done;
		blocks[i] = malloc(blens[i] ? blens[i] : 1);
		if (!blocks[i])
			goto done;
		memcpy(blocks[i], canon, blens[i]);
	}
	for (i = 0; i < nset; i++)
		for (j = i + 1; j < nset; j++)
			if (canon_cmp(blocks[i], blens[i], blocks[j], blens[j]) > 0) {
				unsigned char *tb = blocks[i];
				size_t tl = blens[i];

				blocks[i] = blocks[j];
				blens[i] = blens[j];
				blocks[j] = tb;
				blens[j] = tl;
			}
	{
		unsigned char signer[256];
		size_t slen;
		size_t total = 18;

		if (name_at(msg, len, signer_off, signer, sizeof(signer), &slen) < 0)
			goto done;
		name_lower(signer, slen);
		for (i = 0; i < nset; i++)
			total += blens[i];
		cap = 18 + slen + total + 64;
		signed_data = malloc(cap);
		if (!signed_data)
			goto done;
		memcpy(signed_data, sig_rr->rdata, 18);
		memcpy(signed_data + 18, signer, slen);
		sdl = 18 + slen;
		for (i = 0; i < nset; i++) {
			memcpy(signed_data + sdl, blocks[i], blens[i]);
			sdl += blens[i];
		}
	}
	{
		EVP_MD_CTX *ctx = EVP_MD_CTX_new();
		const unsigned char *sig = msg + sig_off;
		unsigned char *dersig = NULL;

		if (!ctx)
			goto done;
		if (alg == 15) {
			ok = EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, pkey) == 1 &&
			     EVP_DigestVerify(ctx, sig, siglen, signed_data, sdl) == 1;
		} else if (alg == 13 || alg == 14) {
			/* DNSSEC ECDSA signatures are raw R||S; OpenSSL wants DER. */
			size_t half = siglen / 2;
			const EVP_MD *md = alg_digest(alg);

			if (md && siglen == half * 2 && half > 0 && half <= 66) {
				BIGNUM *br = BN_bin2bn(sig, (int)half, NULL);
				BIGNUM *bs = BN_bin2bn(sig + half, (int)half, NULL);

				if (br && bs) {
					ECDSA_SIG *es = ECDSA_SIG_new();

					if (es && ECDSA_SIG_set0(es, br, bs) == 1) {
						int dl = i2d_ECDSA_SIG(es, &dersig);


						if (dl > 0) {
							int vi = EVP_DigestVerifyInit(ctx, NULL, md, NULL, pkey);
							int vu = vi == 1 ? EVP_DigestVerifyUpdate(ctx, signed_data, sdl) : -1;
							int vf = vu == 1 ? EVP_DigestVerifyFinal(ctx, dersig, (size_t)dl) : -1;

							ok = vf == 1;
						}
					}
					if (es)
						ECDSA_SIG_free(es);
					else {
						BN_free(br);
						BN_free(bs);
					}
				} else {
					BN_free(br);
					BN_free(bs);
				}
			}
		} else {
			const EVP_MD *md = alg_digest(alg);

			ok = md && EVP_DigestVerifyInit(ctx, NULL, md, NULL, pkey) == 1 &&
			     EVP_DigestVerifyUpdate(ctx, signed_data, sdl) == 1 &&
			     EVP_DigestVerifyFinal(ctx, sig, siglen) == 1;
		}
		EVP_MD_CTX_free(ctx);
		OPENSSL_free(dersig);
	}
done:
	if (blocks)
		for (i = 0; i < nset; i++)
			free(blocks[i]);
	free(blocks);
	free(blens);
	free(signed_data);
	return ok;
}

/* Fetches one RRset from an upstream (fresh ID, DO=1, TCP on TC).
 * Returns reply length in buf, 0 on timeout/no answer, -errno otherwise. */
static ssize_t fetch_rrset(struct resolved *r, const struct unet_addr *ups,
			   int nup, const unsigned char *zone, size_t zlen,
			   uint16_t qtype, unsigned char *buf, size_t bufsize)
{
	struct question q;
	unsigned char query[DNS_MSG_MAX];
	unsigned char src[DNS_MSG_MAX];
	size_t qlen;
	int i;

	(void)r;
	memset(&q, 0, sizeof(q));
	memcpy(q.name, zone, zlen);
	q.nlen = zlen;
	q.qtype = qtype;
	q.qclass = DNS_CLASS_IN;
	q.qend = DNS_HDR_LEN + zlen + 4;
	memset(src, 0, q.qend);
	put16(src, 0x1234);
	put16(src + 2, DNS_FLAG_RD);
	put16(src + 4, 1);
	memcpy(src + DNS_HDR_LEN, zone, zlen);
	put16(src + DNS_HDR_LEN + zlen, qtype);
	put16(src + DNS_HDR_LEN + zlen + 2, DNS_CLASS_IN);
	qlen = build_upstream_query(src, q.qend, &q, 1, query, sizeof(query));
	if (qlen == 0)
		return -EMSGSIZE;
	for (i = 0; i < nup; i++) {
		int64_t deadline = unet_mono_ms() + RESOLVED_TIMEOUT_MS;
		ssize_t n = forward_udp(&ups[i], query, qlen, buf, bufsize,
					deadline);


		if (n > 0 && (be16(buf + 2) & DNS_FLAG_TC)) {
			n = forward_tcp(&ups[i], query, qlen, buf, bufsize);

		}
		if (n > 0)
			return n;
		if (unet_stop_requested)
			return -EINTR;
	}
	return 0;
}

static int64_t serial_to_time(uint32_t serial)
{
	/* RRSIG times are seconds since epoch modulo 2^32; unwrap near now. */
	int64_t now = (int64_t)time(NULL);
	int64_t base = now & ~0xffffffffLL;
	int64_t v = base + (int64_t)serial;

	if (v < now - 2147483648LL)
		v += 4294967296LL;
	else if (v > now + 2147483648LL)
		v -= 4294967296LL;
	return v;
}

static int sig_time_valid(const unsigned char *rdata)
{
	int64_t now = (int64_t)time(NULL);
	int64_t inc = serial_to_time(be32(rdata + 12));
	int64_t exp = serial_to_time(be32(rdata + 8));

	return now + CLOCK_SKEW_S >= inc && now - CLOCK_SKEW_S <= exp;
}

static EVP_PKEY *zonekey_pkey(struct zonekey *k)
{
	if (!k->pkey)
		k->pkey = import_key(k->rdata, k->rdlen);
	return k->pkey;
}

static struct zone_entry *zone_find(struct resolved *r,
				    const unsigned char *zone, size_t zlen)
{
	int i;

	for (i = 0; i < MAX_ZONE_CACHE; i++)
		if (r->zones[i].used && r->zones[i].zlen == zlen &&
		    name_eq_ci(r->zones[i].zone, zlen, zone, zlen))
			return &r->zones[i];
	return NULL;
}

static void zone_clear(struct zone_entry *z)
{
	int i;

	for (i = 0; i < z->nkeys; i++) {
		free(z->keys[i].rdata);
		if (z->keys[i].pkey)
			EVP_PKEY_free(z->keys[i].pkey);
	}
	memset(z, 0, sizeof(*z));
}

static struct zone_entry *zone_slot(struct resolved *r)
{
	int i, best = -1;
	int64_t best_exp = INT64_MAX;

	for (i = 0; i < MAX_ZONE_CACHE; i++) {
		if (!r->zones[i].used)
			return &r->zones[i];
		if (r->zones[i].expire_ms < best_exp) {
			best_exp = r->zones[i].expire_ms;
			best = i;
		}
	}
	if (best < 0)
		return NULL;
	zone_clear(&r->zones[best]);
	return &r->zones[best];
}

/* Verifies every RRset of covered type in sections [0,1] of msg that has
 * an RRSIG, using keys[] (DNSKEY RRs of the zone). Returns 1 when at
 * least one RRset verified and none failed, 0 when no RRSIGs present or
 * verification failed. Sets *any_sig. */
static int verify_message_rrsets(const unsigned char *msg, size_t len,
				 const struct zonekey *keys, int nkeys,
				 int *any_sig)
{
	struct rr_ref rrs[MAX_RRS];
	int nrr, opt_idx, i, j, verified = 0;

	*any_sig = 0;
	if (parse_rrs(msg, len, rrs, MAX_RRS, &nrr, &opt_idx) < 0)
		return 0;
	for (i = 0; i < nrr; i++) {
		struct rr_ref *sig_rr;
		struct rr_ref set[MAX_RRS];
		int nset = 0, ok = 0;
		uint16_t covered, ktag;
		uint8_t alg;

		if (rrs[i].type != DNS_TYPE_RRSIG || rrs[i].section > 1)
			continue;
		if (rrs[i].rdlen < 18)
			return 0;
		covered = be16(rrs[i].rdata);
		alg = rrs[i].rdata[2];
		ktag = be16(rrs[i].rdata + 16);
		sig_rr = &rrs[i];
		if (!sig_time_valid(sig_rr->rdata)) {

			return 0;
		}
		for (j = 0; j < nrr; j++) {
			if (rrs[j].section != sig_rr->section ||
			    rrs[j].type != covered ||
			    rrs[j].class_ != sig_rr->class_ ||
			    !name_eq_ci(rrs[j].owner, rrs[j].olen,
					sig_rr->owner, sig_rr->olen))
				continue;
			if (nset < MAX_RRS)
				set[nset++] = rrs[j];
		}
		if (nset == 0)
			continue;
		*any_sig = 1;
		for (j = 0; j < nkeys && !ok; j++) {
			EVP_PKEY *pk;

			if (keys[j].keytag != ktag || keys[j].alg != alg)
				continue;
			if (!(keys[j].flags & 0x0100))
				continue;	/* ZONE flag required */
			pk = zonekey_pkey((struct zonekey *)&keys[j]);

			if (!pk)
				continue;
			ok = verify_rrset_sig(pk, msg, len, sig_rr, set, nset);

		}
		if (!ok) {

			return 0;
		}
		verified = 1;
	}
	return verified;
}

/* Collects DNSKEY RRs from a DNSKEY response into keys[]. */
static int collect_dnskeys(const unsigned char *msg, size_t len,
			   struct zonekey *keys, int max)
{
	struct rr_ref rrs[MAX_RRS];
	int nrr, opt_idx, i, n = 0;

	if (parse_rrs(msg, len, rrs, MAX_RRS, &nrr, &opt_idx) < 0)
		return 0;
	for (i = 0; i < nrr && n < max; i++) {
		struct zonekey *k;

		if (rrs[i].type != DNS_TYPE_DNSKEY || rrs[i].section != 0)
			continue;
		if (rrs[i].rdlen < 5 || rrs[i].rdlen > DNSKEY_RDATA_MAX)
			continue;
		k = &keys[n];
		memset(k, 0, sizeof(*k));
		k->rdata = malloc(rrs[i].rdlen);
		if (!k->rdata)
			break;
		memcpy(k->rdata, rrs[i].rdata, rrs[i].rdlen);
		k->rdlen = rrs[i].rdlen;
		k->flags = be16(rrs[i].rdata);
		k->alg = rrs[i].rdata[3];
		k->keytag = dnskey_tag(rrs[i].rdata, rrs[i].rdlen);
		n++;
	}
	return n;
}

/* Checks a DS RRset (in msg) against candidate DNSKEYs: keytag, alg and
 * SHA-256 (type 2) or SHA-1 (type 1) digest over owner || key RDATA. */
static int ds_matches_keys(const unsigned char *msg, size_t len,
			   const unsigned char *zone, size_t zlen,
			   const struct zonekey *keys, int nkeys)
{
	struct rr_ref rrs[MAX_RRS];
	int nrr, opt_idx, i, j;
	unsigned char zname[256];

	if (zlen > sizeof(zname))
		return 0;
	memcpy(zname, zone, zlen);
	name_lower(zname, zlen);

	if (parse_rrs(msg, len, rrs, MAX_RRS, &nrr, &opt_idx) < 0)
		return 0;
	for (i = 0; i < nrr; i++) {
		uint16_t dktag;
		uint8_t dalg, dtype;

		if (rrs[i].type != DNS_TYPE_DS || rrs[i].section != 0)
			continue;
		if (rrs[i].rdlen < 4)
			continue;
		dktag = be16(rrs[i].rdata);
		dalg = rrs[i].rdata[2];
		dtype = rrs[i].rdata[3];
		for (j = 0; j < nkeys; j++) {
			unsigned char digest[EVP_MAX_MD_SIZE];
			unsigned int dlen = 0;
			EVP_MD_CTX *ctx;

			if (keys[j].keytag != dktag || keys[j].alg != dalg)
				continue;
			if (!(keys[j].flags & 0x0100))
				continue;
			ctx = EVP_MD_CTX_new();
			if (!ctx)
				continue;
			if (dtype == 2) {
				if (EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1 &&
				    EVP_DigestUpdate(ctx, zname, zlen) == 1 &&
				    EVP_DigestUpdate(ctx, keys[j].rdata,
						     keys[j].rdlen) == 1 &&
				    EVP_DigestFinal_ex(ctx, digest, &dlen) == 1 &&
				    dlen == 32 && rrs[i].rdlen - 4 == 32 &&
				    memcmp(digest, rrs[i].rdata + 4, 32) == 0) {
					EVP_MD_CTX_free(ctx);
					return 1;
				}
			} else if (dtype == 1) {
				if (EVP_DigestInit_ex(ctx, EVP_sha1(), NULL) == 1 &&
				    EVP_DigestUpdate(ctx, zname, zlen) == 1 &&
				    EVP_DigestUpdate(ctx, keys[j].rdata,
						     keys[j].rdlen) == 1 &&
				    EVP_DigestFinal_ex(ctx, digest, &dlen) == 1 &&
				    dlen == 20 && rrs[i].rdlen - 4 == 20 &&
				    memcmp(digest, rrs[i].rdata + 4, 20) == 0) {
					EVP_MD_CTX_free(ctx);
					return 1;
				}
			}
			EVP_MD_CTX_free(ctx);
		}
	}
	return 0;
}

static int msg_has_ds(const unsigned char *msg, size_t len)
{
	struct rr_ref rrs[MAX_RRS];
	int nrr, opt_idx, i;

	if (parse_rrs(msg, len, rrs, MAX_RRS, &nrr, &opt_idx) < 0)
		return 0;
	for (i = 0; i < nrr; i++)
		if (rrs[i].type == DNS_TYPE_DS && rrs[i].section == 0)
			return 1;
	return 0;
}

static void zonekeys_free(struct zonekey *keys, int nkeys)
{
	int i;

	for (i = 0; i < nkeys; i++) {
		free(keys[i].rdata);
		if (keys[i].pkey)
			EVP_PKEY_free(keys[i].pkey);
		memset(&keys[i], 0, sizeof(keys[i]));
	}
}

/* Stores trust state for a zone, taking ownership of keys[] (may be NULL
 * when nkeys is 0). */
static void zone_store(struct resolved *r, const unsigned char *zone,
		       size_t zlen, int trust, struct zonekey *keys, int nkeys,
		       int64_t expire_ms)
{
	struct zone_entry *z = zone_slot(r);

	if (!z) {
		if (keys)
			zonekeys_free(keys, nkeys);
		return;
	}
	zone_clear(z);
	z->used = 1;
	memcpy(z->zone, zone, zlen);
	z->zlen = zlen;
	z->trust = trust;
	z->has_keys = nkeys > 0;
	z->nkeys = nkeys;
	if (nkeys > 0)
		memcpy(z->keys, keys, sizeof(struct zonekey) * (size_t)nkeys);
	z->expire_ms = expire_ms;
}

/* Determines trust for `zone` by walking the chain from the root anchors:
 * root DNSKEY verified against the anchors, then per level DS at the
 * parent verified with the parent keys, then the zone DNSKEY set verified
 * against DS. Successful results are cached (with keys for SECURE zones).
 * A zone with no DS at its parent is INSECURE. Cryptographic failures are
 * BOGUS; missing data (no keys, no signatures, fetch failure) is
 * UNAVAILABLE, so an upstream that strips DNSSEC cannot by itself turn
 * answers bogus. */
static enum verdict zone_trust(struct resolved *r, const struct unet_addr *ups,
			       int nup, const unsigned char *zone, size_t zlen,
			       int depth)
{
	unsigned char buf[DNS_MSG_MAX];
	struct zone_entry *z;
	struct zonekey collected[MAX_ZONE_KEYS];
	int ncoll, any_sig = 0, ok, i;
	int64_t now = unet_mono_ms();
	ssize_t n;

	z = zone_find(r, zone, zlen);
	if (z) {
		if (z->expire_ms > now)
			return (enum verdict)z->trust;
		zone_clear(z);
	}
	if (depth > 8)
		return V_UNAVAILABLE;

	if (zlen == 1) {	/* root zone: verify against trust anchors */
		struct zonekey anchors[ROOT_ANCHOR_COUNT];

		n = fetch_rrset(r, ups, nup, zone, zlen, DNS_TYPE_DNSKEY,
				buf, sizeof(buf));
		if (n <= 0)
			return V_UNAVAILABLE;
		ncoll = collect_dnskeys(buf, (size_t)n, collected,
					MAX_ZONE_KEYS);
		if (ncoll == 0)
			return V_UNAVAILABLE;
		for (i = 0; i < (int)ROOT_ANCHOR_COUNT; i++) {
			memset(&anchors[i], 0, sizeof(anchors[i]));
			anchors[i].rdata = (unsigned char *)root_anchors[i].rdata;
			anchors[i].rdlen = root_anchors[i].rdlen;
			anchors[i].flags = be16(anchors[i].rdata);
			anchors[i].alg = anchors[i].rdata[3];
			anchors[i].keytag = dnskey_tag(anchors[i].rdata,
						       anchors[i].rdlen);
		}
		ok = verify_message_rrsets(buf, (size_t)n, anchors,
					   (int)ROOT_ANCHOR_COUNT, &any_sig);
		for (i = 0; i < (int)ROOT_ANCHOR_COUNT; i++)
			if (anchors[i].pkey)
				EVP_PKEY_free(anchors[i].pkey);

		if (!ok) {
			zonekeys_free(collected, ncoll);
			return any_sig ? V_BOGUS : V_UNAVAILABLE;
		}
		zone_store(r, zone, zlen, V_SECURE, collected, ncoll,
			   now + 3600000);
		return V_SECURE;
	}

	{
		unsigned char parent[256];
		/* The DS message must survive the DNSKEY fetch below, so the
		 * two fetches use separate buffers. */
		static unsigned char dsbuf[DNS_MSG_MAX];
		unsigned char keybuf[DNS_MSG_MAX];
		size_t plen = parent_name(zone, zlen, parent);
		enum verdict pv = zone_trust(r, ups, nup, parent, plen,
					     depth + 1);
		struct zone_entry *pz;
		ssize_t dn, kn;

		if (pv != V_SECURE)
			return pv;
		pz = zone_find(r, parent, plen);
		if (!pz || !pz->has_keys)
			return V_UNAVAILABLE;

		n = fetch_rrset(r, ups, nup, zone, zlen, DNS_TYPE_DS,
				buf, sizeof(buf));
		if (n <= 0)
			return V_UNAVAILABLE;
		memcpy(dsbuf, buf, (size_t)n);
		dn = n;
		if (!msg_has_ds(dsbuf, (size_t)dn)) {
			zone_store(r, zone, zlen, V_INSECURE, NULL, 0,
				   now + 3600000);
			return V_INSECURE;
		}
		ok = verify_message_rrsets(dsbuf, (size_t)dn, pz->keys, pz->nkeys,
					   &any_sig);

		if (!ok)
			return any_sig ? V_BOGUS : V_UNAVAILABLE;

		kn = fetch_rrset(r, ups, nup, zone, zlen, DNS_TYPE_DNSKEY,
				 keybuf, sizeof(keybuf));
		if (kn <= 0)
			return V_UNAVAILABLE;
		ncoll = collect_dnskeys(keybuf, (size_t)kn, collected,
					MAX_ZONE_KEYS);
		if (ncoll == 0)
			return V_UNAVAILABLE;

		if (!ds_matches_keys(dsbuf, (size_t)dn, zone, zlen, collected,
				     ncoll)) {
			zonekeys_free(collected, ncoll);
			return V_BOGUS;
		}
		ok = verify_message_rrsets(keybuf, (size_t)kn, collected, ncoll,
					   &any_sig);

		if (!ok) {
			zonekeys_free(collected, ncoll);
			return any_sig ? V_BOGUS : V_UNAVAILABLE;
		}
		zone_store(r, zone, zlen, V_SECURE, collected, ncoll,
			   now + 3600000);
		return V_SECURE;
	}
}

/* Validates answer/authority RRsets in an upstream response. Sets
 * *secure_out when at least one RRset verified and nothing was left
 * insecure or unavailable. Negative answers (no RRsets) are not
 * NSEC-proof-validated: they come back INSECURE (or BOGUS when the zone
 * itself is bogus). */
static enum verdict validate_response(struct resolved *r,
				      const struct unet_addr *ups, int nup,
				      const unsigned char *msg, size_t len,
				      const struct question *q, int *secure_out)
{
	struct rr_ref rrs[MAX_RRS];
	int nrr, opt_idx, i, j;
	int verified_any = 0, any_insecure = 0, unavailable = 0, nsets = 0;

	*secure_out = 0;
	if (r->dnssec == DNSSEC_OFF)
		return V_INSECURE;
	if (parse_rrs(msg, len, rrs, MAX_RRS, &nrr, &opt_idx) < 0)
		return V_UNAVAILABLE;

	for (i = 0; i < nrr; i++) {
		struct rr_ref *rr = &rrs[i];
		int sigidx[MAX_RRS];
		int nsig = 0, first = 1;

		if (rr->section > 1 || rr->type == DNS_TYPE_RRSIG ||
		    rr->type == DNS_TYPE_OPT)
			continue;
		for (j = 0; j < i; j++) {
			if (rrs[j].section == rr->section &&
			    rrs[j].type == rr->type &&
			    rrs[j].class_ == rr->class_ &&
			    name_eq_ci(rrs[j].owner, rrs[j].olen, rr->owner,
				       rr->olen)) {
				first = 0;
				break;
			}
		}
		if (!first)
			continue;
		nsets++;
		for (j = 0; j < nrr; j++) {
			if (rrs[j].type != DNS_TYPE_RRSIG ||
			    rrs[j].section != rr->section ||
			    rrs[j].class_ != rr->class_ ||
			    rrs[j].rdlen < 18 ||
			    be16(rrs[j].rdata) != rr->type ||
			    !name_eq_ci(rrs[j].owner, rrs[j].olen, rr->owner,
					rr->olen))
				continue;
			if (nsig < MAX_RRS)
				sigidx[nsig++] = j;
		}
		if (nsig == 0) {
			enum verdict zt = zone_trust(r, ups, nup, rr->owner,
						     rr->olen, 0);

			if (zt == V_BOGUS)
				return V_BOGUS;
			if (zt == V_UNAVAILABLE)
				unavailable = 1;
			else if (zt == V_SECURE)
				return V_BOGUS;	/* unsigned in a signed zone */
			else
				any_insecure = 1;
			continue;
		}
		{
			struct rr_ref *sig_rr = &rrs[sigidx[0]];
			unsigned char signer[256];
			size_t slen;
			struct zone_entry *ze;
			enum verdict zt;
			int verified = 0, k;

			if (name_at(msg, len, (size_t)(sig_rr->rdata - msg) + 18,
				    signer, sizeof(signer), &slen) < 0)
				return V_BOGUS;
			if (!name_has_suffix(rr->owner, rr->olen, signer, slen))
				return V_BOGUS;
			zt = zone_trust(r, ups, nup, signer, slen, 0);
			if (zt == V_BOGUS)
				return V_BOGUS;
			if (zt == V_UNAVAILABLE) {
				unavailable = 1;
				continue;
			}
			if (zt == V_INSECURE) {
				any_insecure = 1;
				continue;
			}
			ze = zone_find(r, signer, slen);
			if (!ze || !ze->has_keys) {
				unavailable = 1;
				continue;
			}
			for (k = 0; k < nsig && !verified; k++) {
				struct rr_ref *sr = &rrs[sigidx[k]];
				struct rr_ref set[MAX_RRS];
				int nset = 0, m;

				if (!sig_time_valid(sr->rdata))
					continue;
				for (m = 0; m < nrr; m++) {
					if (rrs[m].section == sr->section &&
					    rrs[m].type == rr->type &&
					    rrs[m].class_ == sr->class_ &&
					    name_eq_ci(rrs[m].owner, rrs[m].olen,
						       sr->owner, sr->olen) &&
					    nset < MAX_RRS)
						set[nset++] = rrs[m];
				}
				if (nset == 0)
					continue;
				for (m = 0; m < ze->nkeys; m++) {
					struct zonekey *key = &ze->keys[m];
					EVP_PKEY *pk;

					if (key->keytag != be16(sr->rdata + 16) ||
					    key->alg != sr->rdata[2] ||
					    !(key->flags & 0x0100))
						continue;
					pk = zonekey_pkey(key);
					if (pk && verify_rrset_sig(pk, msg, len,
								    sr, set, nset)) {
						verified = 1;
						break;
					}
				}
			}
			if (!verified)
				return V_BOGUS;
			verified_any = 1;
		}
	}

	if (nsets == 0) {
		const unsigned char *zone = q->name;
		size_t zlen = q->nlen;
		enum verdict zt;

		for (i = 0; i < nrr; i++)
			if (rrs[i].section == 1 && rrs[i].type == DNS_TYPE_SOA) {
				zone = rrs[i].owner;
				zlen = rrs[i].olen;
				break;
			}
		zt = zone_trust(r, ups, nup, zone, zlen, 0);
		if (zt == V_BOGUS)
			return V_BOGUS;
		if (zt == V_UNAVAILABLE)
			return V_UNAVAILABLE;
		return V_INSECURE;
	}
	if (unavailable)
		return V_UNAVAILABLE;
	*secure_out = verified_any && !any_insecure;
	return *secure_out ? V_SECURE : V_INSECURE;
}

/* ------------------------------------------------------------------ */
/* Client reply shaping                                                */
/* ------------------------------------------------------------------ */

/* Shapes a response (with or without an OPT RR at opt_idx) for the
 * client: sets ID, RA, RD/CD from the query, AD only for secure answers
 * when the client asked (DO). Adds the client's EDNS OPT when requested,
 * strips it otherwise. Enforces the client's size limit with a truncated
 * (TC) header+question reply when needed. Returns length or 0. */
static size_t shape_reply(const unsigned char *msg, size_t len, int opt_idx,
			  const struct question *q, uint16_t client_id,
			  uint16_t client_flags, int secure,
			  unsigned char *out, size_t outsize)
{
	struct rr_ref rrs[MAX_RRS];
	int nrr, oidx2;
	size_t limit, need;
	uint16_t flags;

	if (parse_rrs(msg, len, rrs, MAX_RRS, &nrr, &oidx2) < 0)
		return 0;
	(void)oidx2;
	if (q->has_edns) {
		limit = q->edns_size;
		if (limit < 512)
			limit = 512;
		if (limit > 4096)
			limit = 4096;
	} else {
		limit = 512;
	}
	need = len;
	if (!q->has_edns && opt_idx >= 0)
		need = len - (rrs[opt_idx].rr_end - rrs[opt_idx].rr_start);
	else if (q->has_edns && opt_idx < 0)
		need = len + 11;

	if (need > limit || need > outsize) {
		/* Truncated reply: header + question, TC set. */
		if (q->qend > outsize)
			return 0;
		memcpy(out, msg, q->qend);
		flags = be16(msg + 2);
		flags = (uint16_t)(flags | DNS_FLAG_QR | DNS_FLAG_TC |
				   DNS_FLAG_RA);
		flags = (uint16_t)(flags & ~DNS_FLAG_AD & ~0x000f);
		if (client_flags & DNS_FLAG_RD)
			flags |= DNS_FLAG_RD;
		else
			flags = (uint16_t)(flags & ~DNS_FLAG_RD);
		if (client_flags & DNS_FLAG_CD)
			flags |= DNS_FLAG_CD;
		else
			flags = (uint16_t)(flags & ~DNS_FLAG_CD);
		put16(out, client_id);
		put16(out + 2, flags);
		put16(out + 6, 0);
		put16(out + 8, 0);
		put16(out + 10, 0);
		return q->qend;
	}

	if (opt_idx >= 0 && !q->has_edns) {
		size_t os = rrs[opt_idx].rr_start, oe = rrs[opt_idx].rr_end;

		memcpy(out, msg, os);
		memcpy(out + os, msg + oe, len - oe);
		put16(out + 10, (uint16_t)(be16(out + 10) - 1));
	} else {
		memcpy(out, msg, len);
		if (q->has_edns && opt_idx < 0) {
			out[len] = 0;
			put16(out + len + 1, DNS_TYPE_OPT);
			put16(out + len + 3, 1232);
			put16(out + len + 5, 0);
			put16(out + len + 7, q->do_bit ? DNS_FLAG_DO : 0);
			put16(out + len + 9, 0);
			put16(out + 10, (uint16_t)(be16(out + 10) + 1));
		}
	}
	if (opt_idx >= 0 && q->has_edns) {
		size_t os = rrs[opt_idx].rr_start;

		/* Update DO bit to match the client's request; keep the
		 * upstream's size field and ext-rcode (already 0). */
		put16(out + os + 7, q->do_bit ? DNS_FLAG_DO : 0);
	}
	flags = be16(out + 2);
	flags = (uint16_t)(flags | DNS_FLAG_QR | DNS_FLAG_RA);
	if (client_flags & DNS_FLAG_RD)
		flags |= DNS_FLAG_RD;
	else
		flags = (uint16_t)(flags & ~DNS_FLAG_RD);
	if (secure && q->do_bit)
		flags |= DNS_FLAG_AD;
	else
		flags = (uint16_t)(flags & ~DNS_FLAG_AD);
	if (client_flags & DNS_FLAG_CD)
		flags |= DNS_FLAG_CD;
	else
		flags = (uint16_t)(flags & ~DNS_FLAG_CD);
	put16(out, client_id);
	put16(out + 2, flags);
	return need;
}

/* ------------------------------------------------------------------ */
/* Query handling                                                      */
/* ------------------------------------------------------------------ */

static size_t handle_query(struct resolved *r, const unsigned char *query,
			   size_t qlen, unsigned char *reply, size_t rsize)
{
	static unsigned char upstream_resp[DNS_TCP_MAX];
	struct question q;
	uint16_t client_id = be16(query);
	uint16_t client_flags = be16(query + 2);
	struct unet_addr ups[UNET_MAX_DNS];
	int nup, i;
	unsigned char lname[256];

	check_flush_file(r);
	if (parse_question(query, qlen, &q) < 0) {
		struct question empty;

		memset(&empty, 0, sizeof(empty));
		return build_error(query, qlen, &empty, DNS_RCODE_FORMERR,
				   reply, rsize);
	}
	if (client_flags & DNS_FLAG_OPCODE) {
		return build_error(query, qlen, &q, DNS_RCODE_NOTIMP,
				   reply, rsize);
	}
	memcpy(lname, q.name, q.nlen);
	name_lower(lname, q.nlen);

	/* Cache lookup (IN class only). */
	if (q.qclass == DNS_CLASS_IN && r->cache && r->cache_max > 0) {
		struct cache_entry *e = cache_find(r, lname, q.nlen, q.qtype,
						   q.qclass);

		if (e) {
			size_t n;
			static unsigned char shaped[DNS_MSG_MAX];

			if (e->expire_ms <= unet_mono_ms()) {
				free(e->msg);
				e->msg = NULL;
				e->used = 0;
			} else if ((n = cache_reply(e, client_id, client_flags,
						    &q, reply, rsize)) > 0) {
				size_t m = shape_reply(reply, n, -1, &q,
						       client_id, client_flags,
						       e->secure, shaped,
						       sizeof(shaped));

				if (m > 0) {
					memcpy(reply, shaped, m);
					return m;
				}
				return n;
			}
		}
	}

	nup = refresh_upstream(r, ups, UNET_MAX_DNS);
	if (nup <= 0) {
		if (!r->warned_unavailable) {
			unet_log("no upstream DNS configured; SERVFAIL");
			r->warned_unavailable = 1;
		}
		return build_error(query, qlen, &q, DNS_RCODE_SERVFAIL,
				   reply, rsize);
	}
	r->warned_unavailable = 0;

	{
		int want_dnssec = (r->dnssec != DNSSEC_OFF &&
				   q.qclass == DNS_CLASS_IN &&
				   !(client_flags & DNS_FLAG_CD));
		int saw_bogus = 0, saw_unavailable = 0;

		for (i = 0; i < nup; i++) {
			unsigned char uquery[DNS_MSG_MAX];
			size_t uqlen;
			ssize_t n;
			int64_t deadline;
			struct rr_ref rrs[MAX_RRS];
			int nrr, opt_idx;

			uqlen = build_upstream_query(query, qlen, &q,
						     want_dnssec, uquery,
						     sizeof(uquery));
			if (uqlen == 0)
				continue;
			deadline = unet_mono_ms() + RESOLVED_TIMEOUT_MS;
			n = forward_udp(&ups[i], uquery, uqlen, upstream_resp,
					sizeof(upstream_resp), deadline);
			if (n > 0 && (be16(upstream_resp + 2) & DNS_FLAG_TC))
				n = forward_tcp(&ups[i], uquery, uqlen,
						upstream_resp,
						sizeof(upstream_resp));
			if (n <= 0) {
				if (unet_stop_requested)
					break;
				continue;
			}
			if (parse_rrs(upstream_resp, (size_t)n, rrs, MAX_RRS,
				      &nrr, &opt_idx) < 0)
				continue;

			if (q.qclass != DNS_CLASS_IN || r->dnssec == DNSSEC_OFF ||
			    (client_flags & DNS_FLAG_CD)) {
				size_t m = shape_reply(upstream_resp, (size_t)n,
						       opt_idx, &q, client_id,
						       client_flags, 0,
						       reply, rsize);

				if (m > 0)
					return m;
				continue;
			}
			{
				int secure = 0;
				enum verdict v = validate_response(
					r, ups, nup, upstream_resp, (size_t)n,
					&q, &secure);

				if (v == V_BOGUS) {
					saw_bogus = 1;
					continue;
				}
				if (v == V_UNAVAILABLE) {
					saw_unavailable = 1;
					if (r->dnssec == DNSSEC_VALIDATE)
						continue;
					/* opportunistic: serve insecure */
				}
				if (q.qclass == DNS_CLASS_IN && r->cache &&
				    r->cache_max > 0)
					cache_store(r, lname, q.nlen, q.qtype,
						    q.qclass, upstream_resp,
						    (size_t)n, opt_idx, rrs, nrr,
						    secure);
				{
					size_t m = shape_reply(upstream_resp,
							       (size_t)n, opt_idx,
							       &q, client_id,
							       client_flags,
							       secure, reply,
							       rsize);

					if (m > 0)
						return m;
				}
			}
		}
		(void)saw_bogus;
		(void)saw_unavailable;
	}
	return build_error(query, qlen, &q, DNS_RCODE_SERVFAIL, reply, rsize);
}

/* ------------------------------------------------------------------ */
/* Server                                                              */
/* ------------------------------------------------------------------ */

static const char *dnssec_mode_name(enum dnssec_mode m)
{
	switch (m) {
	case DNSSEC_OFF:
		return "off";
	case DNSSEC_VALIDATE:
		return "validate";
	default:
		return "opportunistic";
	}
}

static int serve(struct resolved *r)
{
	unsigned char query[DNS_MSG_MAX];
	unsigned char reply[DNS_MSG_MAX];
	struct sockaddr_storage from;
	socklen_t flen;
	int64_t last_purge = 0;

	unet_install_signal_handlers();
	if (r->listen_addr.family == AF_INET6) {
		struct sockaddr_in6 sa;

		memset(&sa, 0, sizeof(sa));
		sa.sin6_family = AF_INET6;
		sa.sin6_port = htons(r->listen_port);
		sa.sin6_addr = r->listen_addr.addr.v6;
		if (r->listen_addr.scope[0])
			sa.sin6_scope_id =
				(uint32_t)if_nametoindex(r->listen_addr.scope);
		r->fd = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		if (r->fd < 0 ||
		    bind(r->fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
			unet_log("cannot bind listen socket: %s", strerror(errno));
			return -errno;
		}
	} else {
		struct sockaddr_in sa;

		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_port = htons(r->listen_port);
		sa.sin_addr = r->listen_addr.addr.v4;
		r->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		if (r->fd < 0 ||
		    bind(r->fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
			unet_log("cannot bind listen socket: %s", strerror(errno));
			return -errno;
		}
	}
	{
		char ip[INET6_ADDRSTRLEN + IFNAMSIZ + 2];
		char text[INET6_ADDRSTRLEN + IFNAMSIZ + 64];

		unet_addr_to_str(&r->listen_addr, ip, sizeof(ip));
		if (r->listen_addr.family == AF_INET6)
			snprintf(text, sizeof(text), "[%s]:%u", ip,
				 r->listen_port);
		else
			snprintf(text, sizeof(text), "%s:%u", ip, r->listen_port);
		unet_log("listening on %s (dnssec: %s, cache: %d)",
			 text, dnssec_mode_name(r->dnssec), r->cache_max);
	}

	while (!unet_stop_requested) {
		struct pollfd pfd = { .fd = r->fd, .events = POLLIN };
		ssize_t n;

		if (poll(&pfd, 1, 1000) < 0) {
			if (errno == EINTR)
				continue;
			unet_log("poll: %s", strerror(errno));
			break;
		}
		check_flush_file(r);
		if (unet_mono_ms() - last_purge > 60000) {
			cache_purge_expired(r);
			last_purge = unet_mono_ms();
		}
		if (!(pfd.revents & POLLIN))
			continue;
		flen = sizeof(from);
		n = recvfrom(r->fd, query, sizeof(query), 0,
			     (struct sockaddr *)&from, &flen);
		if (n < DNS_HDR_LEN)
			continue;
		if (be16(query + 2) & DNS_FLAG_QR)
			continue;
		if (r->verbose) {
			struct question q;
			char name[320];

			if (parse_question(query, (size_t)n, &q) == 0) {
				name_to_str(q.name, q.nlen, name, sizeof(name));
				unet_log("query %s type %u class %u",
					 name, q.qtype, q.qclass);
			}
		}
		{
			size_t m = handle_query(r, query, (size_t)n, reply,
						sizeof(reply));

			if (m > 0)
				(void)sendto(r->fd, reply, m, 0,
					     (struct sockaddr *)&from, flen);
		}
	}
	close(r->fd);
	r->fd = -1;
	unet_log("stopped");
	return 0;
}

static void usage(FILE *out)
{
	fprintf(out,
		"Usage: uinit-resolved [--root DIR] [--listen ADDR[:PORT]] [--check] [-v]\n"
		"                      [--cache-size N] [--no-cache] [--dnssec MODE]\n"
		"                      [--help] [--version]\n"
		"\n"
		"  --root DIR        read upstream servers below DIR (staging/tests)\n"
		"  --listen ADDR     loopback address and optional port to serve on\n"
		"                    (IPv4 or IPv6; IPv6 may use [ADDR]:PORT)\n"
		"                    (default %s:%d)\n"
		"  --check           validate options and upstream config, then exit\n"
		"  --cache-size N    response cache entries, 0..%d (default %d)\n"
		"  --no-cache        disable the response cache\n"
		"  --dnssec MODE     off, opportunistic (default), or validate\n"
		"  --no-dnssec       same as --dnssec=off\n"
		"  -v                log each query and its upstream\n",
		RESOLVED_DEFAULT_IP, RESOLVED_DEFAULT_PORT,
		CACHE_MAX_LIMIT, CACHE_MAX_DEFAULT);
}

/* Parses "ADDR", "ADDR:PORT", or "[ADDR]:PORT" for either family. */
static int parse_listen(const char *s, struct unet_addr *addr, uint16_t *port)
{
	char host[INET6_ADDRSTRLEN + IFNAMSIZ + 2];
	const char *portstr = NULL;
	unsigned long p = RESOLVED_DEFAULT_PORT;
	size_t hlen;

	memset(addr, 0, sizeof(*addr));
	if (s[0] == '[') {
		const char *close = strchr(s, ']');

		if (!close)
			return -EINVAL;
		hlen = (size_t)(close - (s + 1));
		if (hlen >= sizeof(host))
			return -EINVAL;
		memcpy(host, s + 1, hlen);
		host[hlen] = '\0';
		if (close[1] == ':')
			portstr = close + 2;
		else if (close[1] != '\0')
			return -EINVAL;
	} else {
		const char *colon = strrchr(s, ':');
		const char *first = strchr(s, ':');

		/* A single colon separates host:port for IPv4. Multiple colons
		 * mean a bare IPv6 address with no port. */
		if (colon && colon == first) {
			hlen = (size_t)(colon - s);
			if (hlen >= sizeof(host))
				return -EINVAL;
			memcpy(host, s, hlen);
			host[hlen] = '\0';
			portstr = colon + 1;
		} else {
			if (strlen(s) >= sizeof(host))
				return -EINVAL;
			strcpy(host, s);
		}
	}
	if (portstr) {
		char *end;

		errno = 0;
		p = strtoul(portstr, &end, 10);
		if (errno || end == portstr || *end || p == 0 || p > 65535)
			return -EINVAL;
	}
	if (unet_parse_ip(host, addr) < 0)
		return -EINVAL;
	*port = (uint16_t)p;
	return 0;
}

static int parse_dnssec_mode(const char *s, enum dnssec_mode *out)
{
	if (!strcmp(s, "off")) {
		*out = DNSSEC_OFF;
		return 0;
	}
	if (!strcmp(s, "opportunistic") || !strcmp(s, "opportunist")) {
		*out = DNSSEC_OPPORTUNISTIC;
		return 0;
	}
	if (!strcmp(s, "validate") || !strcmp(s, "validating")) {
		*out = DNSSEC_VALIDATE;
		return 0;
	}
	return -1;
}

static int parse_cache_size(const char *s, int *out)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno || end == s || *end || v < 0 || v > CACHE_MAX_LIMIT)
		return -1;
	*out = (int)v;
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
	r.listen_addr.family = AF_INET;
	inet_pton(AF_INET, RESOLVED_DEFAULT_IP, &r.listen_addr.addr.v4);
	r.listen_port = RESOLVED_DEFAULT_PORT;
	r.dnssec = DNSSEC_OPPORTUNISTIC;
	r.cache_max = CACHE_MAX_DEFAULT;
	r.fd = -1;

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
		} else if (!strcmp(argv[i], "--cache-size") && i + 1 < argc) {
			if (parse_cache_size(argv[++i], &r.cache_max) < 0) {
				unet_log("invalid --cache-size value");
				return UNET_EX_USAGE;
			}
		} else if (!strncmp(argv[i], "--cache-size=", 13)) {
			if (parse_cache_size(argv[i] + 13, &r.cache_max) < 0) {
				unet_log("invalid --cache-size value");
				return UNET_EX_USAGE;
			}
		} else if (!strcmp(argv[i], "--no-cache")) {
			r.cache_max = 0;
		} else if (!strcmp(argv[i], "--dnssec") && i + 1 < argc) {
			if (parse_dnssec_mode(argv[++i], &r.dnssec) < 0) {
				unet_log("invalid --dnssec mode");
				return UNET_EX_USAGE;
			}
		} else if (!strncmp(argv[i], "--dnssec=", 9)) {
			if (parse_dnssec_mode(argv[i] + 9, &r.dnssec) < 0) {
				unet_log("invalid --dnssec mode");
				return UNET_EX_USAGE;
			}
		} else if (!strcmp(argv[i], "--no-dnssec")) {
			r.dnssec = DNSSEC_OFF;
		} else if (!strcmp(argv[i], "--validate")) {
			r.dnssec = DNSSEC_VALIDATE;
		} else {
			usage(stderr);
			return UNET_EX_USAGE;
		}
	}

	if (unet_join_path(r.upstream_path, sizeof(r.upstream_path), r.root,
			   UNET_UPSTREAM_REL) < 0 ||
	    unet_join_path(r.flush_path, sizeof(r.flush_path), r.root,
			   "run/network/cache-flush") < 0) {
		unet_log("root path too long");
		return UNET_EX_CONFIG;
	}

	if (check) {
		struct unet_addr dns[UNET_MAX_DNS];
		int n = load_upstream(r.upstream_path, dns, UNET_MAX_DNS);

		if (n < 0) {
			unet_log("cannot read %s: %s", r.upstream_path,
				 strerror(-n));
			return UNET_EX_CONFIG;
		}
		printf("upstream servers: %d\n", n);
		for (i = 0; i < n; i++) {
			char a[INET6_ADDRSTRLEN + IFNAMSIZ + 2];

			printf("upstream: %s\n",
			       unet_addr_to_str(&dns[i], a, sizeof(a)));
		}
		printf("cache-size: %d\n", r.cache_max);
		printf("dnssec: %s\n", dnssec_mode_name(r.dnssec));
		return 0;
	}

	if (r.cache_max > 0) {
		r.cache = calloc((size_t)r.cache_max, sizeof(struct cache_entry));
		if (!r.cache) {
			unet_log("cannot allocate cache");
			return UNET_EX_CONFIG;
		}
	}
	{
		int rc = serve(&r);
		int i2;

		if (r.cache) {
			for (i2 = 0; i2 < r.cache_max; i2++)
				free(r.cache[i2].msg);
			free(r.cache);
		}
		for (i2 = 0; i2 < MAX_ZONE_CACHE; i2++)
			zone_clear(&r.zones[i2]);
		return rc < 0 ? UNET_EX_CONFIG : 0;
	}
}
