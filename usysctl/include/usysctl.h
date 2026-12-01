/*
 * usysctl.h - shared types and entry points for the usysctl requester and
 * the usysctl daemon. Both roles live in the same executable.
 */
#ifndef USYSCTL_H
#define USYSCTL_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>
#include <time.h>

#define USYSCTL_VERSION              "0.1.2"
#define USYSCTL_DEFAULT_CONFIG       "/data/system/etc/usysctl.d.xml"
#define USYSCTL_DEFAULT_SOCKET       "/run/usysctl/usysctl.sock"
#define USYSCTL_REQ_MAX              65536
#define USYSCTL_NAME_MAX             64
#define USYSCTL_DEFAULT_STOP_TIMEOUT 10     /* seconds between SIGTERM and SIGKILL */
#define USYSCTL_RESPAWN_LIMIT        10     /* quick crashes before giving up */
#define USYSCTL_RESPAWN_DELAY        2      /* seconds between respawns */
#define USYSCTL_STABLE_SECS          30     /* uptime that resets the crash count */

/* A tokenised argument list. v holds n strings (not NULL-terminated). */
struct argvec {
	char **v;
	size_t n;
};

/* A <flag> element: a named switch with the arguments for each state. */
struct flagdef {
	char *name;
	struct argvec on;
	struct argvec off;
	bool state;                 /* runtime: true while the flag is on */
};

enum svc_state {
	SVC_STOPPED,
	SVC_RUNNING,
	SVC_STOPPING,               /* SIGTERM sent, waiting for exit */
};

/* A <service> element. Config fields are set by config_load(); the rest is
 * runtime state owned by the daemon. */
struct svcdef {
	char *name;
	char *exec;
	char *user;
	char *group;
	char *log;
	struct argvec base;
	struct flagdef *flags;
	size_t nflags;
	bool autostart;
	bool respawn;
	unsigned stop_timeout;

	bool wanted;                /* enabled: started at boot and respawned */
	enum svc_state state;
	pid_t pid;
	bool restart_pending;       /* start again once the current process exits */
	unsigned crashes;
	time_t started;
	time_t stop_deadline;
	time_t restart_at;
	int last_status;
};

struct config {
	struct svcdef *svcs;
	size_t nsvcs;
};

struct usysctl_opts {
	const char *socket_path;
	const char *config_path;
	bool foreground;
	bool all;
};

/* config.c */
int config_load(const char *path, struct config *cfg, char *err, size_t errlen);
void config_free(struct config *cfg);
struct svcdef *config_find(struct config *cfg, const char *name);
bool valid_name(const char *s);
int argvec_split(const char *s, struct argvec *out, char *err, size_t errlen);
void argvec_free(struct argvec *av);

/* daemon.c: runs the daemon until shut down. */
int daemon_run(const struct usysctl_opts *o);

/* client.c: sends one request to the daemon and prints the replies. */
int client_run(const struct usysctl_opts *o, const char *self,
	       const char *verb, char **args, size_t nargs);

#endif /* USYSCTL_H */
