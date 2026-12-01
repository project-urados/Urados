/*
 * config.c - parse /etc/usysctl.d.xml and split shell-style argument strings.
 *
 * Every error is reported through the caller's buffer and the function returns
 * -1. Nothing is partially loaded: on failure the config is freed and left
 * empty. Out-of-memory is fatal, as it is for the rest of the daemon.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libxml/parser.h>
#include <libxml/tree.h>

#include "usysctl.h"

static void seterr(char *err, size_t errlen, const char *fmt, ...)
{
	va_list ap;

	if (!err || errlen == 0)
		return;
	va_start(ap, fmt);
	vsnprintf(err, errlen, fmt, ap);
	va_end(ap);
}

static char *xdup(const char *s)
{
	char *d = strdup(s);

	if (!d) {
		perror("usysctl");
		exit(1);
	}
	return d;
}

bool valid_name(const char *s)
{
	size_t n;

	if (!s)
		return false;
	n = strlen(s);
	if (n == 0 || n > USYSCTL_NAME_MAX || s[0] == '-' || s[0] == '.')
		return false;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];

		if (!isalnum(c) && c != '_' && c != '-' && c != '.')
			return false;
	}
	return true;
}

void argvec_free(struct argvec *av)
{
	for (size_t i = 0; i < av->n; i++)
		free(av->v[i]);
	free(av->v);
	av->v = NULL;
	av->n = 0;
}

/*
 * Split s like a shell would: whitespace separates words, single quotes are
 * literal, double quotes allow \" and \\, and a backslash escapes the next
 * character outside quotes. No variable or command expansion is done.
 */
int argvec_split(const char *s, struct argvec *out, char *err, size_t errlen)
{
	size_t len = strlen(s), ti = 0, n = 0, cap = 0;
	char *tok = calloc(len + 1, 1);
	char **v = NULL;
	bool have = false;
	char quote = 0;

	out->v = NULL;
	out->n = 0;
	if (!tok) {
		seterr(err, errlen, "out of memory");
		return -1;
	}

	for (const char *p = s;; p++) {
		char c = *p;

		if (quote) {
			if (c == '\0') {
				seterr(err, errlen, "unterminated quote in \"%s\"", s);
				goto fail;
			}
			if (c == quote) {
				quote = 0;
				continue;
			}
			if (c == '\\' && quote == '"' && (p[1] == '"' || p[1] == '\\'))
				c = *++p;
			tok[ti++] = c;
			continue;
		}
		if (c == '\0' || isspace((unsigned char)c)) {
			if (have) {
				if (n == cap) {
					char **nv;

					cap = cap ? cap * 2 : 8;
					nv = realloc(v, cap * sizeof *nv);
					if (!nv) {
						seterr(err, errlen, "out of memory");
						goto fail;
					}
					v = nv;
				}
				tok[ti] = '\0';
				v[n++] = xdup(tok);
				ti = 0;
				have = false;
			}
			if (c == '\0')
				break;
			continue;
		}
		if (c == '\'' || c == '"') {
			quote = c;
			have = true;
			continue;
		}
		if (c == '\\' && p[1] != '\0')
			c = *++p;
		tok[ti++] = c;
		have = true;
	}

	free(tok);
	out->v = v;
	out->n = n;
	return 0;

fail:
	free(tok);
	for (size_t i = 0; i < n; i++)
		free(v[i]);
	free(v);
	return -1;
}

static void flagdef_free(struct flagdef *f)
{
	free(f->name);
	argvec_free(&f->on);
	argvec_free(&f->off);
	memset(f, 0, sizeof *f);
}

static void svcdef_free(struct svcdef *s)
{
	free(s->name);
	free(s->exec);
	free(s->user);
	free(s->group);
	free(s->log);
	argvec_free(&s->base);
	for (size_t i = 0; i < s->nflags; i++)
		flagdef_free(&s->flags[i]);
	free(s->flags);
	memset(s, 0, sizeof *s);
}

void config_free(struct config *cfg)
{
	for (size_t i = 0; i < cfg->nsvcs; i++)
		svcdef_free(&cfg->svcs[i]);
	free(cfg->svcs);
	memset(cfg, 0, sizeof *cfg);
}

struct svcdef *config_find(struct config *cfg, const char *name)
{
	for (size_t i = 0; i < cfg->nsvcs; i++) {
		if (!strcmp(cfg->svcs[i].name, name))
			return &cfg->svcs[i];
	}
	return NULL;
}

/* XML helpers. Returned strings are heap copies owned by the caller. */

static char *prop(xmlNodePtr n, const char *attr)
{
	xmlChar *x = xmlGetProp(n, BAD_CAST attr);
	char *s;

	if (!x)
		return NULL;
	s = xdup((const char *)x);
	xmlFree(x);
	return s;
}

static char *text(xmlNodePtr n)
{
	xmlChar *x = xmlNodeGetContent(n);
	char *s = xdup(x ? (const char *)x : "");

	xmlFree(x);
	return s;
}

static int parse_bool(const char *v, bool *out)
{
	if (!strcmp(v, "yes")) {
		*out = true;
		return 0;
	}
	if (!strcmp(v, "no")) {
		*out = false;
		return 0;
	}
	return -1;
}

static int prop_bool(xmlNodePtr n, const char *attr, bool *out, const char *svc,
		     char *err, size_t errlen)
{
	char *v = prop(n, attr);
	int rc = 0;

	if (!v)
		return 0;
	if (parse_bool(v, out) != 0) {
		seterr(err, errlen, "service %s: %s must be yes or no", svc, attr);
		rc = -1;
	}
	free(v);
	return rc;
}

static int parse_timeout(xmlNodePtr n, struct svcdef *s, char *err, size_t errlen)
{
	char *v = prop(n, "stop_timeout");
	char *end = NULL;
	unsigned long t;
	int rc = 0;

	if (!v)
		return 0;
	errno = 0;
	t = strtoul(v, &end, 10);
	if (!isdigit((unsigned char)v[0]) || *end != '\0' || errno || t < 1 || t > 600) {
		seterr(err, errlen, "service %s: stop_timeout must be 1..600 seconds", s->name);
		rc = -1;
	} else {
		s->stop_timeout = (unsigned)t;
	}
	free(v);
	return rc;
}

/* <flag name="x" default="on|off"><on>ARGS</on><off>ARGS</off></flag> */
static int parse_flag(xmlNodePtr n, struct svcdef *s, char *err, size_t errlen)
{
	struct flagdef f;
	char *name = prop(n, "name");
	char *def = prop(n, "default");
	bool on_seen = false, off_seen = false;
	int rc = -1;

	memset(&f, 0, sizeof f);
	if (!valid_name(name)) {
		seterr(err, errlen, "service %s: flag has a missing or invalid name", s->name);
		goto out;
	}
	for (size_t i = 0; i < s->nflags; i++) {
		if (!strcmp(s->flags[i].name, name)) {
			seterr(err, errlen, "service %s: duplicate flag %s", s->name, name);
			goto out;
		}
	}
	if (def && !strcmp(def, "on")) {
		f.state = true;
	} else if (def && strcmp(def, "off") != 0) {
		seterr(err, errlen, "service %s: flag %s default must be on or off",
		       s->name, name);
		goto out;
	}

	f.name = name;
	name = NULL;

	for (xmlNodePtr c = n->children; c; c = c->next) {
		struct argvec *dst;
		bool *seen;
		char *t;
		int r;

		if (c->type != XML_ELEMENT_NODE)
			continue;
		if (!xmlStrcmp(c->name, BAD_CAST "on")) {
			dst = &f.on;
			seen = &on_seen;
		} else if (!xmlStrcmp(c->name, BAD_CAST "off")) {
			dst = &f.off;
			seen = &off_seen;
		} else {
			seterr(err, errlen, "service %s: unknown element <%s> in flag %s",
			       s->name, (const char *)c->name, f.name);
			goto out_f;
		}
		if (*seen) {
			seterr(err, errlen, "service %s: flag %s has two <%s> elements",
			       s->name, f.name, (const char *)c->name);
			goto out_f;
		}
		*seen = true;
		t = text(c);
		r = argvec_split(t, dst, err, errlen);
		free(t);
		if (r != 0)
			goto out_f;
	}

	{
		struct flagdef *nf = realloc(s->flags, (s->nflags + 1) * sizeof *nf);

		if (!nf) {
			seterr(err, errlen, "out of memory");
			goto out_f;
		}
		s->flags = nf;
		s->flags[s->nflags++] = f;
	}
	rc = 0;
	goto out;

out_f:
	flagdef_free(&f);
out:
	free(name);
	free(def);
	return rc;
}

/* <service name exec [autostart respawn user group log stop_timeout]> */
static int parse_service(xmlNodePtr n, struct config *cfg, char *err, size_t errlen)
{
	struct svcdef s;
	int rc = -1;

	memset(&s, 0, sizeof s);
	s.stop_timeout = USYSCTL_DEFAULT_STOP_TIMEOUT;

	s.name = prop(n, "name");
	if (!valid_name(s.name)) {
		seterr(err, errlen, "service has a missing or invalid name");
		goto out;
	}
	if (config_find(cfg, s.name)) {
		seterr(err, errlen, "duplicate service %s", s.name);
		goto out;
	}
	s.exec = prop(n, "exec");
	if (!s.exec || s.exec[0] != '/') {
		seterr(err, errlen, "service %s: exec must be an absolute path", s.name);
		goto out;
	}
	s.user = prop(n, "user");
	s.group = prop(n, "group");
	s.log = prop(n, "log");
	if (s.log && s.log[0] != '/') {
		seterr(err, errlen, "service %s: log must be an absolute path", s.name);
		goto out;
	}
	if (prop_bool(n, "autostart", &s.autostart, s.name, err, errlen) != 0)
		goto out;
	if (prop_bool(n, "respawn", &s.respawn, s.name, err, errlen) != 0)
		goto out;
	if (parse_timeout(n, &s, err, errlen) != 0)
		goto out;
	s.wanted = s.autostart;

	for (xmlNodePtr c = n->children; c; c = c->next) {
		if (c->type != XML_ELEMENT_NODE)
			continue;
		if (!xmlStrcmp(c->name, BAD_CAST "args")) {
			char *t = text(c);
			int r;

			argvec_free(&s.base);
			r = argvec_split(t, &s.base, err, errlen);
			free(t);
			if (r != 0)
				goto out;
		} else if (!xmlStrcmp(c->name, BAD_CAST "flag")) {
			if (parse_flag(c, &s, err, errlen) != 0)
				goto out;
		} else {
			seterr(err, errlen, "service %s: unknown element <%s>",
			       s.name, (const char *)c->name);
			goto out;
		}
	}

	{
		struct svcdef *ns = realloc(cfg->svcs, (cfg->nsvcs + 1) * sizeof *ns);

		if (!ns) {
			seterr(err, errlen, "out of memory");
			goto out;
		}
		cfg->svcs = ns;
		cfg->svcs[cfg->nsvcs++] = s;     /* ownership moves to cfg */
	}
	return 0;

out:
	svcdef_free(&s);
	return rc;
}

int config_load(const char *path, struct config *cfg, char *err, size_t errlen)
{
	xmlDocPtr doc;
	xmlNodePtr root;

	memset(cfg, 0, sizeof *cfg);
	doc = xmlReadFile(path, NULL, XML_PARSE_NONET);
	if (!doc) {
		seterr(err, errlen, "cannot read or parse %s", path);
		return -1;
	}
	root = xmlDocGetRootElement(doc);
	if (!root || xmlStrcmp(root->name, BAD_CAST "usysctl")) {
		seterr(err, errlen, "%s: root element must be <usysctl>", path);
		goto fail;
	}
	for (xmlNodePtr n = root->children; n; n = n->next) {
		if (n->type != XML_ELEMENT_NODE)
			continue;
		if (xmlStrcmp(n->name, BAD_CAST "service")) {
			seterr(err, errlen, "%s: unknown element <%s>", path,
			       (const char *)n->name);
			goto fail;
		}
		if (parse_service(n, cfg, err, errlen) != 0)
			goto fail;
	}
	xmlFreeDoc(doc);
	return 0;

fail:
	config_free(cfg);
	xmlFreeDoc(doc);
	return -1;
}
