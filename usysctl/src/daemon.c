/*
 * daemon.c - the usysctl daemon.
 *
 * The daemon owns every child process. It listens on a UNIX stream socket,
 * handles one short line-based request per connection, and supervises the
 * services defined in the configuration file:
 *
 *   - Services marked autostart="yes" are started at boot.
 *   - Services marked respawn="yes" that are enabled are restarted after an
 *     unexpected exit. Repeated quick crashes stop the restarts.
 *   - A flag change restarts a running service so its new arguments apply.
 *
 * Request protocol (one line per connection, then the daemon replies and
 * closes):
 *
 *   ping
 *   status [SERVICE]
 *   start|stop|restart|enable|disable SERVICE
 *   flag SERVICE FLAG on|off
 *   reload
 *   shutdown
 *
 * Replies are "OK" or "ERR <message>", followed by optional tab-separated
 * data lines. Read-only requests are open to any local user. Changing requests
 * are accepted only from root or the daemon's own user, as checked with
 * SO_PEERCRED.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <sys/time.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include "usysctl.h"

#define REQ_TOKENS 4

static struct config cfg;
static struct usysctl_opts opts;
static volatile sig_atomic_t quit_requested;
static volatile sig_atomic_t reload_requested;
static int listen_fd = -1;

static void on_quit(int sig)
{
	(void)sig;
	quit_requested = 1;
}

static void on_hup(int sig)
{
	(void)sig;
	reload_requested = 1;
}

/* Monotonic seconds. Used for every timer so wall-clock changes do not matter. */
static time_t mono(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

static const char *state_name(enum svc_state st)
{
	switch (st) {
	case SVC_RUNNING:
		return "running";
	case SVC_STOPPING:
		return "stopping";
	default:
		return "stopped";
	}
}

/* Build argv for execv: exec, base args, then the args of each flag in its
 * current state. The strings are owned by cfg; only the array is allocated. */
static char **build_argv(const struct svcdef *s)
{
	size_t n = 2 + s->base.n;
	size_t k = 0;
	char **av;

	for (size_t i = 0; i < s->nflags; i++)
		n += s->flags[i].state ? s->flags[i].on.n : s->flags[i].off.n;

	av = calloc(n, sizeof *av);
	if (!av)
		return NULL;
	av[k++] = s->exec;
	for (size_t i = 0; i < s->base.n; i++)
		av[k++] = s->base.v[i];
	for (size_t i = 0; i < s->nflags; i++) {
		const struct flagdef *f = &s->flags[i];
		const struct argvec *a = f->state ? &f->on : &f->off;

		for (size_t j = 0; j < a->n; j++)
			av[k++] = a->v[j];
	}
	av[k] = NULL;
	return av;
}

static struct flagdef *find_flag(struct svcdef *s, const char *name)
{
	for (size_t i = 0; i < s->nflags; i++) {
		if (!strcmp(s->flags[i].name, name))
			return &s->flags[i];
	}
	return NULL;
}

static void sendall(int fd, const char *buf, size_t len)
{
	while (len) {
		ssize_t w = send(fd, buf, len, MSG_NOSIGNAL);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		buf += w;
		len -= (size_t)w;
	}
}

/* Send one formatted line, terminated by a newline. Long lines are truncated. */
static void sendline(int fd, const char *fmt, ...)
{
	char buf[4096];
	va_list ap;
	int n;
	size_t len;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	len = (size_t)n < sizeof buf - 2 ? (size_t)n : sizeof buf - 2;
	buf[len] = '\n';
	sendall(fd, buf, len + 1);
}

/* "flag=on,other=off" or "-" when the service has no flags. */
static void flag_summary(const struct svcdef *s, char *buf, size_t len)
{
	size_t off = 0;

	if (s->nflags == 0) {
		snprintf(buf, len, "-");
		return;
	}
	buf[0] = '\0';
	for (size_t i = 0; i < s->nflags && off < len; i++) {
		int w = snprintf(buf + off, len - off, "%s%s=%s", i ? "," : "",
				 s->flags[i].name, s->flags[i].state ? "on" : "off");

		if (w < 0)
			break;
		off += (size_t)w < len - off ? (size_t)w : len - off - 1;
	}
}

/* ---- process control --------------------------------------------------- */

/*
 * Start a service. The child calls setsid so that the whole service is one
 * process group, which lets stop signals reach every descendant. Any failure
 * before exec is reported back through a CLOEXEC pipe.
 */
static int spawn(struct svcdef *s, char *err, size_t errlen)
{
	struct passwd *pw = NULL;
	struct group *gr = NULL;
	uid_t uid = getuid();
	gid_t gid = getgid();
	bool have_uid = false, have_gid = false;
	char **av;
	int ep[2];
	pid_t pid;
	int child_errno = 0;
	ssize_t n;

	if (s->user) {
		pw = getpwnam(s->user);
		if (!pw) {
			snprintf(err, errlen, "unknown user %s", s->user);
			return -1;
		}
		uid = pw->pw_uid;
		gid = pw->pw_gid;
		have_uid = have_gid = true;
	}
	if (s->group) {
		gr = getgrnam(s->group);
		if (!gr) {
			snprintf(err, errlen, "unknown group %s", s->group);
			return -1;
		}
		gid = gr->gr_gid;
		have_gid = true;
	}
	if (((have_uid && uid != getuid()) || (have_gid && gid != getgid())) &&
	    getuid() != 0) {
		snprintf(err, errlen, "must be root to run %s as another user or group",
			 s->name);
		return -1;
	}

	av = build_argv(s);
	if (!av) {
		snprintf(err, errlen, "out of memory");
		return -1;
	}
	if (pipe2(ep, O_CLOEXEC) != 0) {
		snprintf(err, errlen, "pipe: %s", strerror(errno));
		free(av);
		return -1;
	}

	pid = fork();
	if (pid < 0) {
		snprintf(err, errlen, "fork: %s", strerror(errno));
		close(ep[0]);
		close(ep[1]);
		free(av);
		return -1;
	}

#define CHILD_FAIL()                                              \
	do {                                                      \
		int _e = errno;                                   \
		ssize_t _w = write(ep[1], &_e, sizeof _e);        \
		(void)_w;                                         \
		_exit(127);                                       \
	} while (0)

	if (pid == 0) {
		int fd;

		close(ep[0]);
		signal(SIGTERM, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		signal(SIGHUP, SIG_DFL);
		signal(SIGPIPE, SIG_DFL);

		if (setsid() < 0)
			CHILD_FAIL();

		fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			CHILD_FAIL();
		if (dup2(fd, 0) < 0)
			CHILD_FAIL();
		close(fd);

		if (s->log)
			fd = open(s->log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
		else
			fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
		if (fd < 0)
			CHILD_FAIL();
		if (dup2(fd, 1) < 0 || dup2(fd, 2) < 0)
			CHILD_FAIL();
		close(fd);

		if (getuid() == 0) {
			if (pw) {
				if (initgroups(pw->pw_name, gid) != 0)
					CHILD_FAIL();
			} else if (have_gid) {
				if (setgroups(0, NULL) != 0)
					CHILD_FAIL();
			}
			if (have_gid && setgid(gid) != 0)
				CHILD_FAIL();
			if (have_uid && setuid(uid) != 0)
				CHILD_FAIL();
		}

		clearenv();
		setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
		if (pw) {
			setenv("HOME", pw->pw_dir, 1);
			setenv("USER", pw->pw_name, 1);
			setenv("LOGNAME", pw->pw_name, 1);
		}

		execv(av[0], av);
		CHILD_FAIL();
	}
#undef CHILD_FAIL

	close(ep[1]);
	free(av);
	do {
		n = read(ep[0], &child_errno, sizeof child_errno);
	} while (n < 0 && errno == EINTR);
	close(ep[0]);

	if (n == (ssize_t)sizeof child_errno) {
		while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
			;
		snprintf(err, errlen, "cannot start %s: %s", s->exec,
			 strerror(child_errno));
		return -1;
	}

	s->pid = pid;
	s->state = SVC_RUNNING;
	s->started = mono();
	s->restart_at = 0;
	syslog(LOG_INFO, "started %s (pid %ld)", s->name, (long)pid);
	return 0;
}

/* After a failed start, schedule another try if the service is still enabled. */
static void schedule_respawn(struct svcdef *s)
{
	if (!s->wanted || !s->respawn)
		return;
	if (s->crashes >= USYSCTL_RESPAWN_LIMIT) {
		s->wanted = false;
		s->restart_at = 0;
		syslog(LOG_ERR, "%s keeps failing; giving up (enable it again to retry)",
		       s->name);
		return;
	}
	s->restart_at = mono() + USYSCTL_RESPAWN_DELAY;
}

static int start_svc(struct svcdef *s, char *err, size_t errlen)
{
	if (spawn(s, err, errlen) == 0)
		return 0;
	s->crashes++;
	schedule_respawn(s);
	return -1;
}

/* Ask a running service to exit. SIGKILL follows if it misses the deadline. */
static void begin_stop(struct svcdef *s)
{
	s->restart_at = 0;
	if (s->state != SVC_RUNNING)
		return;
	if (kill(-s->pid, SIGTERM) != 0)
		kill(s->pid, SIGTERM);
	s->state = SVC_STOPPING;
	s->stop_deadline = mono() + s->stop_timeout;
	syslog(LOG_INFO, "stopping %s", s->name);
}

static void service_exited(struct svcdef *s, int status)
{
	char err[256];

	s->pid = 0;
	s->last_status = status;
	if (s->state == SVC_STOPPING) {
		s->state = SVC_STOPPED;
		syslog(LOG_INFO, "stopped %s", s->name);
	} else {
		s->state = SVC_STOPPED;
		if (mono() - s->started < USYSCTL_STABLE_SECS)
			s->crashes++;
		else
			s->crashes = 0;
		syslog(LOG_WARNING, "%s exited unexpectedly (status %d)", s->name, status);
		if (!s->restart_pending)
			schedule_respawn(s);
	}

	if (s->restart_pending) {
		s->restart_pending = false;
		s->restart_at = 0;
		if (start_svc(s, err, sizeof err) != 0)
			syslog(LOG_ERR, "restart of %s failed: %s", s->name, err);
	}
}

static void reap(void)
{
	for (;;) {
		int st = 0;
		pid_t p = waitpid(-1, &st, WNOHANG);

		if (p <= 0)
			break;
		for (size_t i = 0; i < cfg.nsvcs; i++) {
			if (cfg.svcs[i].pid == p) {
				service_exited(&cfg.svcs[i], st);
				break;
			}
		}
	}
}

/* Periodic work: escalate stops, run scheduled respawns, and reset crash counts. */
static void tick(void)
{
	time_t t = mono();

	for (size_t i = 0; i < cfg.nsvcs; i++) {
		struct svcdef *s = &cfg.svcs[i];
		char err[256];

		if (s->state == SVC_STOPPING && t >= s->stop_deadline) {
			syslog(LOG_WARNING, "%s did not exit in time; sending SIGKILL", s->name);
			if (kill(-s->pid, SIGKILL) != 0)
				kill(s->pid, SIGKILL);
		}
		if (s->state == SVC_RUNNING && s->crashes &&
		    t - s->started >= USYSCTL_STABLE_SECS)
			s->crashes = 0;
		if (s->state == SVC_STOPPED && s->restart_at && t >= s->restart_at) {
			s->restart_at = 0;
			if (s->wanted && start_svc(s, err, sizeof err) != 0)
				syslog(LOG_ERR, "respawn of %s failed: %s", s->name, err);
		}
	}
}

/* ---- request handlers --------------------------------------------------- */

static void reply_status(int fd, struct svcdef *s, bool detail)
{
	char flags[1024];
	char pid[16];

	flag_summary(s, flags, sizeof flags);
	if (s->pid > 0)
		snprintf(pid, sizeof pid, "%ld", (long)s->pid);
	else
		snprintf(pid, sizeof pid, "-");
	sendline(fd, "%s\t%s\t%s\t%s\t%s", s->name, state_name(s->state), pid,
		 s->wanted ? "yes" : "no", flags);
	if (detail) {
		char **av = build_argv(s);

		if (av) {
			char cmd[2048];
			size_t off = 0;

			cmd[0] = '\0';
			for (size_t i = 0; av[i] && off + 2 < sizeof cmd; i++) {
				int w = snprintf(cmd + off, sizeof cmd - off, "%s%s",
						 i ? " " : "", av[i]);

				if (w < 0)
					break;
				off += (size_t)w < sizeof cmd - off ? (size_t)w : sizeof cmd - off - 1;
			}
			sendline(fd, "command\t%s", cmd);
			free(av);
		}
	}
}

static void handle_status(int fd, char **tok, int ntok)
{
	bool found = false;

	if (ntok == 2) {
		struct svcdef *s = config_find(&cfg, tok[1]);

		if (!s) {
			sendline(fd, "ERR no such service: %s", tok[1]);
			return;
		}
		sendline(fd, "OK");
		sendline(fd, "NAME\tSTATE\tPID\tENABLED\tFLAGS");
		reply_status(fd, s, true);
		return;
	}
	sendline(fd, "OK");
	sendline(fd, "NAME\tSTATE\tPID\tENABLED\tFLAGS");
	for (size_t i = 0; i < cfg.nsvcs; i++) {
		found = true;
		reply_status(fd, &cfg.svcs[i], false);
	}
	if (!found)
		sendline(fd, "no services defined");
}

/* Turn a flag on or off. A running service is restarted so the change applies. */
static void handle_flag(int fd, char **tok)
{
	struct svcdef *s = config_find(&cfg, tok[1]);
	struct flagdef *f;
	bool on = !strcmp(tok[3], "on");

	if (!s) {
		sendline(fd, "ERR no such service: %s", tok[1]);
		return;
	}
	f = find_flag(s, tok[2]);
	if (!f) {
		sendline(fd, "ERR service %s has no flag %s", s->name, tok[2]);
		return;
	}
	sendline(fd, "OK");
	if (f->state == on) {
		sendline(fd, "%s flag %s is already %s", s->name, f->name, tok[3]);
		return;
	}
	f->state = on;
	syslog(LOG_INFO, "%s: flag %s set %s", s->name, f->name, tok[3]);
	/* Only a running service is restarted. A stopping one has been asked to
	 * stop and must not be brought back; the new state applies on next start. */
	if (s->state == SVC_RUNNING) {
		s->restart_pending = true;
		begin_stop(s);
		sendline(fd, "%s flag %s %s; restarting to apply", s->name, f->name, tok[3]);
	} else {
		sendline(fd, "%s flag %s %s; applies on next start", s->name, f->name, tok[3]);
	}
}

static void handle_service_verb(int fd, const char *verb, struct svcdef *s)
{
	char err[256];

	if (!strcmp(verb, "start")) {
		if (s->state == SVC_RUNNING) {
			sendline(fd, "OK");
			sendline(fd, "%s is already running", s->name);
		} else if (s->state == SVC_STOPPING) {
			s->restart_pending = true;
			sendline(fd, "OK");
			sendline(fd, "%s will start once it has stopped", s->name);
		} else if (start_svc(s, err, sizeof err) != 0) {
			sendline(fd, "ERR %s", err);
		} else {
			sendline(fd, "OK");
		}
	} else if (!strcmp(verb, "stop")) {
		s->restart_pending = false;
		begin_stop(s);
		sendline(fd, "OK");
	} else if (!strcmp(verb, "restart")) {
		if (s->state == SVC_STOPPED) {
			if (start_svc(s, err, sizeof err) != 0) {
				sendline(fd, "ERR %s", err);
				return;
			}
		} else {
			s->restart_pending = true;
			begin_stop(s);
		}
		sendline(fd, "OK");
	} else if (!strcmp(verb, "enable")) {
		s->wanted = true;
		s->crashes = 0;
		if (s->state == SVC_STOPPED && start_svc(s, err, sizeof err) != 0) {
			sendline(fd, "ERR %s", err);
			return;
		}
		sendline(fd, "OK");
	} else { /* disable */
		s->wanted = false;
		s->restart_at = 0;
		s->restart_pending = false;
		begin_stop(s);
		sendline(fd, "OK");
	}
}

/*
 * Reload the config file. Runtime state is kept for services that still exist.
 * A removed service must not be running. Running services keep the arguments
 * they started with until their next restart.
 */
static void reload_config(int fd)
{
	struct config nc;
	char err[512];
	bool *is_new;

	if (config_load(opts.config_path, &nc, err, sizeof err) != 0) {
		if (fd >= 0)
			sendline(fd, "ERR %s", err);
		syslog(LOG_ERR, "reload failed: %s", err);
		return;
	}
	for (size_t i = 0; i < cfg.nsvcs; i++) {
		struct svcdef *o = &cfg.svcs[i];

		if ((o->pid > 0 || o->restart_pending) && !config_find(&nc, o->name)) {
			snprintf(err, sizeof err,
				 "running service %s was removed from the config; stop it first",
				 o->name);
			config_free(&nc);
			if (fd >= 0)
				sendline(fd, "ERR %s", err);
			syslog(LOG_ERR, "reload refused: %s", err);
			return;
		}
	}

	is_new = calloc(nc.nsvcs ? nc.nsvcs : 1, sizeof *is_new);
	if (!is_new) {
		config_free(&nc);
		if (fd >= 0)
			sendline(fd, "ERR out of memory");
		return;
	}
	for (size_t i = 0; i < nc.nsvcs; i++) {
		struct svcdef *n = &nc.svcs[i];
		struct svcdef *o = config_find(&cfg, n->name);

		if (!o) {
			is_new[i] = true;
			n->wanted = n->autostart;
			continue;
		}
		n->wanted = o->wanted;
		n->state = o->state;
		n->pid = o->pid;
		n->restart_pending = o->restart_pending;
		n->restart_at = o->restart_at;
		n->stop_deadline = o->stop_deadline;
		n->started = o->started;
		n->crashes = o->crashes;
		n->last_status = o->last_status;
		for (size_t j = 0; j < n->nflags; j++) {
			struct flagdef *of = find_flag(o, n->flags[j].name);

			if (of)
				n->flags[j].state = of->state;
		}
	}

	config_free(&cfg);
	cfg = nc;
	syslog(LOG_INFO, "reloaded config: %zu services", cfg.nsvcs);
	if (fd >= 0)
		sendline(fd, "OK");

	for (size_t i = 0; i < cfg.nsvcs; i++) {
		struct svcdef *s = &cfg.svcs[i];

		if (is_new[i] && s->autostart && start_svc(s, err, sizeof err) != 0)
			syslog(LOG_ERR, "cannot start new service %s: %s", s->name, err);
	}
	free(is_new);
}

/* Read one '\n'-terminated request. Returns 0 on success. */
static int read_request(int fd, char *buf, size_t cap)
{
	size_t len = 0;

	for (;;) {
		ssize_t r = recv(fd, buf + len, cap - 1 - len, 0);
		char *nl;

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		len += (size_t)r;
		nl = memchr(buf, '\n', len);
		if (nl) {
			*nl = '\0';
			return 0;
		}
		if (len >= cap - 1)
			return -2;
	}
}

/* Split on single spaces. Returns the token count, or -1 if there are too many. */
static int tokenize(char *line, char **tok, int max)
{
	char *save = NULL;
	int n = 0;

	for (char *t = strtok_r(line, " ", &save); t; t = strtok_r(NULL, " ", &save)) {
		if (n == max)
			return -1;
		tok[n++] = t;
	}
	return n;
}

static void handle_client(int fd)
{
	static char buf[USYSCTL_REQ_MAX];
	char *tok[REQ_TOKENS];
	struct ucred uc;
	socklen_t ul = sizeof uc;
	int ntok;
	const char *verb;
	bool mutate;
	int want_min = 0, want_max = 0;

	if (read_request(fd, buf, sizeof buf) != 0) {
		sendline(fd, "ERR malformed or oversized request");
		return;
	}
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &uc, &ul) != 0) {
		sendline(fd, "ERR cannot read peer credentials");
		return;
	}
	ntok = tokenize(buf, tok, REQ_TOKENS);
	if (ntok <= 0) {
		sendline(fd, "ERR empty request");
		return;
	}
	verb = tok[0];

	if (!strcmp(verb, "ping")) {
		want_min = want_max = 1;
		mutate = false;
	} else if (!strcmp(verb, "status")) {
		want_min = 1;
		want_max = 2;
		mutate = false;
	} else if (!strcmp(verb, "start") || !strcmp(verb, "stop") ||
		   !strcmp(verb, "restart") || !strcmp(verb, "enable") ||
		   !strcmp(verb, "disable")) {
		want_min = want_max = 2;
		mutate = true;
	} else if (!strcmp(verb, "flag")) {
		want_min = want_max = 4;
		mutate = true;
	} else if (!strcmp(verb, "reload") || !strcmp(verb, "shutdown")) {
		want_min = want_max = 1;
		mutate = true;
	} else {
		sendline(fd, "ERR unknown command: %s", verb);
		return;
	}

	if (ntok < want_min || ntok > want_max) {
		sendline(fd, "ERR wrong number of arguments for %s", verb);
		return;
	}
	if (mutate && uc.uid != 0 && uc.uid != getuid()) {
		sendline(fd, "ERR permission denied: changing services requires root");
		return;
	}

	if (!strcmp(verb, "ping")) {
		sendline(fd, "OK");
	} else if (!strcmp(verb, "status")) {
		handle_status(fd, tok, ntok);
	} else if (!strcmp(verb, "flag")) {
		if (strcmp(tok[3], "on") && strcmp(tok[3], "off")) {
			sendline(fd, "ERR flag state must be on or off");
			return;
		}
		handle_flag(fd, tok);
	} else if (!strcmp(verb, "reload")) {
		reload_config(fd);
	} else if (!strcmp(verb, "shutdown")) {
		sendline(fd, "OK");
		sendline(fd, "shutting down");
		quit_requested = 1;
	} else {
		struct svcdef *s = config_find(&cfg, tok[1]);

		if (!s)
			sendline(fd, "ERR no such service: %s", tok[1]);
		else
			handle_service_verb(fd, verb, s);
	}
}

/* ---- startup and shutdown ----------------------------------------------- */

static int socket_listen(const char *path, char *err, size_t errlen)
{
	struct sockaddr_un a;
	struct stat st;
	char *dir;
	char *slash;
	int fd;

	if (strlen(path) >= sizeof a.sun_path) {
		snprintf(err, errlen, "socket path too long: %s", path);
		return -1;
	}
	memset(&a, 0, sizeof a);
	a.sun_family = AF_UNIX;
	strcpy(a.sun_path, path);

	dir = strdup(path);
	if (!dir) {
		snprintf(err, errlen, "out of memory");
		return -1;
	}
	slash = strrchr(dir, '/');
	if (slash && slash != dir) {
		*slash = '\0';
		if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
			snprintf(err, errlen, "cannot create %s: %s", dir, strerror(errno));
			free(dir);
			return -1;
		}
	}
	free(dir);

	if (lstat(path, &st) == 0) {
		if (!S_ISSOCK(st.st_mode)) {
			snprintf(err, errlen, "%s exists and is not a socket", path);
			return -1;
		}
		/* A live daemon is still listening: do not steal its socket. */
		fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof a) == 0) {
			close(fd);
			snprintf(err, errlen, "daemon already running on %s", path);
			return -1;
		}
		if (fd >= 0)
			close(fd);
		unlink(path);
	}

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		snprintf(err, errlen, "socket: %s", strerror(errno));
		return -1;
	}
	if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0) {
		snprintf(err, errlen, "bind %s: %s", path, strerror(errno));
		close(fd);
		return -1;
	}
	/* Any local user may send read-only requests. Changes are checked by peer UID. */
	if (chmod(path, 0666) != 0 || listen(fd, 16) != 0) {
		snprintf(err, errlen, "listen %s: %s", path, strerror(errno));
		close(fd);
		unlink(path);
		return -1;
	}
	listen_fd = fd;
	return 0;
}

static int daemonize(void)
{
	int fd;
	pid_t p = fork();

	if (p < 0)
		return -1;
	if (p > 0)
		_exit(0);
	if (setsid() < 0)
		return -1;
	if (chdir("/") != 0)
		return -1;
	umask(022);
	fd = open("/dev/null", O_RDWR);
	if (fd >= 0) {
		dup2(fd, 0);
		dup2(fd, 1);
		dup2(fd, 2);
		if (fd > 2)
			close(fd);
	}
	return 0;
}

/* Stop every service and wait for them to exit before the daemon returns. */
static void shutdown_all(void)
{
	for (size_t i = 0; i < cfg.nsvcs; i++) {
		struct svcdef *s = &cfg.svcs[i];

		s->wanted = false;
		s->restart_pending = false;
		begin_stop(s);
	}
	for (;;) {
		bool active = false;

		for (size_t i = 0; i < cfg.nsvcs; i++) {
			if (cfg.svcs[i].pid > 0)
				active = true;
		}
		if (!active)
			break;
		reap();
		tick();
		poll(NULL, 0, 100);
	}
}

int daemon_run(const struct usysctl_opts *o)
{
	char err[512];
	struct sigaction sa;

	opts = *o;
	openlog("usysctl", LOG_PID | LOG_NDELAY | (opts.foreground ? LOG_PERROR : 0),
		LOG_DAEMON);

	if (config_load(opts.config_path, &cfg, err, sizeof err) != 0) {
		fprintf(stderr, "usysctl: %s\n", err);
		return 1;
	}
	if (socket_listen(opts.socket_path, err, sizeof err) != 0) {
		fprintf(stderr, "usysctl: %s\n", err);
		config_free(&cfg);
		return 1;
	}

	signal(SIGPIPE, SIG_IGN);
	memset(&sa, 0, sizeof sa);
	sigemptyset(&sa.sa_mask);
	sa.sa_handler = on_quit;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sa.sa_handler = on_hup;
	sigaction(SIGHUP, &sa, NULL);

	if (!opts.foreground && daemonize() != 0) {
		fprintf(stderr, "usysctl: cannot daemonize: %s\n", strerror(errno));
		return 1;
	}

	syslog(LOG_INFO, "usysctl %s started, %zu services", USYSCTL_VERSION, cfg.nsvcs);
	for (size_t i = 0; i < cfg.nsvcs; i++) {
		struct svcdef *s = &cfg.svcs[i];

		if (s->autostart && start_svc(s, err, sizeof err) != 0)
			syslog(LOG_ERR, "cannot start %s: %s", s->name, err);
	}

	while (!quit_requested) {
		struct pollfd p = { .fd = listen_fd, .events = POLLIN };
		int r = poll(&p, 1, 200);

		if (r < 0 && errno != EINTR) {
			syslog(LOG_ERR, "poll: %s", strerror(errno));
			break;
		}
		if (r > 0 && (p.revents & POLLIN)) {
			int c = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);

			if (c >= 0) {
				struct timeval tv = { .tv_sec = 2 };

				setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
				handle_client(c);
				close(c);
			}
		}
		if (reload_requested) {
			reload_requested = 0;
			reload_config(-1);
		}
		reap();
		tick();
	}

	syslog(LOG_INFO, "shutting down");
	shutdown_all();
	close(listen_fd);
	unlink(opts.socket_path);
	config_free(&cfg);
	closelog();
	return 0;
}
