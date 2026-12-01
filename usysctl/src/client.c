/*
 * client.c - the requester side of usysctl. It sends one request line to the
 * daemon and prints the reply. It never touches service processes itself.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "usysctl.h"

static int connect_daemon(const char *path)
{
	struct sockaddr_un a;
	int fd;

	if (strlen(path) >= sizeof a.sun_path)
		return -1;
	memset(&a, 0, sizeof a);
	a.sun_family = AF_UNIX;
	strcpy(a.sun_path, path);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/*
 * Start the daemon in the background by running this same executable with
 * the "daemon" verb. The daemon forks once more and detaches, so the wait
 * here only covers the first fork. Then poll the socket until it answers.
 */
static int spawn_daemon(const struct usysctl_opts *o)
{
	pid_t p = fork();
	int st;

	if (p < 0) {
		perror("usysctl: fork");
		return -1;
	}
	if (p == 0) {
		/* /proc/self/exe is this binary even when it was found through PATH. */
		execl("/proc/self/exe", "usysctl", "daemon", "-c", o->config_path,
		      "-s", o->socket_path, (char *)NULL);
		_exit(127);
	}
	while (waitpid(p, &st, 0) < 0 && errno == EINTR)
		;
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
		return -1;

	for (int i = 0; i < 100; i++) {
		int fd = connect_daemon(o->socket_path);

		if (fd >= 0)
			return fd;
		struct timespec ts = { .tv_nsec = 50 * 1000 * 1000 };
		nanosleep(&ts, NULL);
	}
	return -1;
}

static int send_all(int fd, const char *buf, size_t len)
{
	while (len) {
		ssize_t w = send(fd, buf, len, MSG_NOSIGNAL);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		buf += w;
		len -= (size_t)w;
	}
	return 0;
}

/*
 * Build the request line from the verb and its arguments. Arguments may not
 * contain spaces or newlines. The daemon validates every field anyway.
 */
static int build_request(const char *verb, char **args, size_t nargs,
			 char *out, size_t outlen)
{
	size_t off = 0;
	int w;

	w = snprintf(out, outlen, "%s", verb);
	if (w < 0 || (size_t)w >= outlen)
		return -1;
	off = (size_t)w;
	for (size_t i = 0; i < nargs; i++) {
		if (strpbrk(args[i], " \t\n") != NULL)
			return -1;
		w = snprintf(out + off, outlen - off, " %s", args[i]);
		if (w < 0 || (size_t)w >= outlen - off)
			return -1;
		off += (size_t)w;
	}
	if (off + 2 > outlen)
		return -1;
	out[off++] = '\n';
	out[off] = '\0';
	return 0;
}

/*
 * Copy the reply to stdout until the daemon closes the connection. Exit status
 * is 0 only if the first line is exactly "OK"; anything else is a failure.
 */
static int print_reply(int fd)
{
	char buf[4096];
	char first[64] = "";
	size_t fl = 0;
	bool first_done = false;

	for (;;) {
		ssize_t r = recv(fd, buf, sizeof buf, 0);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			perror("usysctl: recv");
			return 1;
		}
		if (r == 0)
			break;
		fwrite(buf, 1, (size_t)r, stdout);
		for (ssize_t i = 0; !first_done && i < r; i++) {
			if (buf[i] == '\n' || fl >= sizeof first - 1) {
				first_done = true;
				break;
			}
			first[fl++] = buf[i];
		}
		first[fl] = '\0';
		if (buf[r - 1] == '\n' || fl >= sizeof first - 1)
			first_done = true;
	}
	fflush(stdout);
	return strcmp(first, "OK") == 0 ? 0 : 1;
}

static void usage_request(const char *self)
{
	fprintf(stderr,
		"usage: %s [-c CONFIG] [-s SOCKET] COMMAND [ARGS]\n"
		"  status [SERVICE]          show services and their flags\n"
		"  start|stop|restart SVC    control a service process\n"
		"  enable|disable SVC        keep a service running (or stopped) at boot\n"
		"  flag SVC FLAG on|off      switch a flag and restart the service to apply it\n"
		"  reload                    re-read the configuration file\n"
		"  shutdown                  stop all services and the daemon\n"
		"  ping                      check that the daemon is answering\n"
		"  daemon [-f]               run the daemon (-f: stay in the foreground)\n",
		self);
}

int client_run(const struct usysctl_opts *o, const char *self,
	       const char *verb, char **args, size_t nargs)
{
	char req[USYSCTL_REQ_MAX];
	int fd;
	int rc;

	if (build_request(verb, args, nargs, req, sizeof req) != 0) {
		fprintf(stderr, "usysctl: invalid request\n");
		usage_request(self);
		return 2;
	}

	fd = connect_daemon(o->socket_path);
	if (fd < 0) {
		/* The daemon is started on demand so any command works after boot. */
		fd = spawn_daemon(o);
		if (fd < 0) {
			fprintf(stderr, "usysctl: cannot start daemon at %s\n", o->socket_path);
			return 1;
		}
	}

	if (send_all(fd, req, strlen(req)) != 0) {
		perror("usysctl: send");
		close(fd);
		return 1;
	}
	shutdown(fd, SHUT_WR);
	rc = print_reply(fd);
	close(fd);
	return rc;
}
