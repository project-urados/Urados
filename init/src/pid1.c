/*
 * pid1.c - PID 1 duties: signal handling, the shutdown sequence, and supervision.
 *
 * As PID 1, uinit never exits, because exiting PID 1 panics the kernel. After
 * the boot it reaps orphaned processes and waits for a request from the
 * shutdown tool (shutdown.c): SIGUSR1 powers off, SIGUSR2 reboots.
 *
 * A shutdown request gives the shutdown units UINIT_SHUTDOWN_TIMEOUT seconds:
 *   1. The boot stops at its next statement or blocking wait (run.c, exec.c).
 *      uinit sends SIGTERM to the processes that boot units started, and only
 *      to those (see uinit_track_child). It does not signal anything else.
 *   2. A runner process runs every *.uinit file in
 *      <root>/urados/etc/urados/init/shutdown/ in name order. The shutdown units
 *      send SIGTERM to the processes uinit does not handle, wait for them to
 *      exit on their own. uinit ignores SIGTERM, so a unit that sends SIGTERM
 *      to everything cannot stop uinit.
 *   3. When the runner has finished, or the time is up, uinit calls sync(),
 *      unmounts remaining filesystems except /, /dev, /proc, /sys, and /vendor,
 *      then calls reboot(2). A runner still active at the deadline is not
 *      killed by uinit; the kernel's shutdown ends it.
 *
 * A staged root (--root) never calls reboot(2). uinit returns 0 instead, so the
 * tests can run it inside a PID namespace.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "uinit.h"

enum request {
    REQ_NONE,
    REQ_POWEROFF,
    REQ_REBOOT,
};

/* Written by signal handlers only. sig_atomic_t makes reading it safe. */
static volatile sig_atomic_t request = REQ_NONE;
static volatile sig_atomic_t alarm_fired;
/* Set once the shutdown starts. Later requests are ignored, and the runner's units are not stopped. */
static volatile sig_atomic_t shutting_down;

/*
 * Processes that uinit started from boot units and has not yet reaped. A
 * shutdown sends SIGTERM to these, and only these. The shutdown units handle
 * the rest. A pid stays here until it is reaped, so it cannot be reused while
 * listed.
 */
#define UINIT_MAX_TRACKED 256
static pid_t tracked[UINIT_MAX_TRACKED];

void uinit_track_child(pid_t pid)
{
    size_t i;

    for (i = 0; i < UINIT_MAX_TRACKED; i++) {
        if (tracked[i] == 0) {
            tracked[i] = pid;
            return;
        }
    }
    uinit_log("too many boot processes to track; pid %ld will not get SIGTERM at shutdown",
              (long)pid);
}

void uinit_untrack_child(pid_t pid)
{
    size_t i;

    for (i = 0; i < UINIT_MAX_TRACKED; i++) {
        if (tracked[i] == pid) {
            tracked[i] = 0;
            return;
        }
    }
}

/* True when a shutdown request is waiting and has not been acted on yet. */
int uinit_shutdown_pending(void)
{
    return request != REQ_NONE && !shutting_down;
}

/* Reaps every child that has already ended, and forgets its tracking. */
static void reap_ended(void)
{
    pid_t pid;

    while ((pid = waitpid(-1, NULL, WNOHANG)) > 0)
        uinit_untrack_child(pid);
}

/* SIGTERM to every process that a boot unit started and that is still running. */
static void term_boot_processes(void)
{
    size_t i;
    int sent = 0;

    for (i = 0; i < UINIT_MAX_TRACKED; i++) {
        if (tracked[i] > 1 && kill(tracked[i], SIGTERM) == 0)
            sent++;
    }
    uinit_log("sent SIGTERM to %d boot process(es)", sent);
}

static void on_request(int sig)
{
    if (request == REQ_NONE)
        request = (sig == UINIT_SIG_REBOOT) ? REQ_REBOOT : REQ_POWEROFF;
}

static void on_alarm(int sig)
{
    (void)sig;
    alarm_fired = 1;
}

/* Does nothing itself. Its job is to interrupt sigsuspend() when a child ends. */
static void on_child(int sig)
{
    (void)sig;
}

void uinit_pid1_signals(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);

    /*
     * No SA_RESTART: a request must interrupt a blocking waitpid() during the
     * boot, so that the boot stops and the shutdown can start.
     */
    sa.sa_handler = on_request;
    sigaction(UINIT_SIG_POWEROFF, &sa, NULL);
    sigaction(UINIT_SIG_REBOOT, &sa, NULL);

    /*
     * SA_RESTART: a child that ends during the boot must not make a read of a
     * unit file fail with EINTR.
     */
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sa.sa_handler = on_child;
    sigaction(SIGCHLD, &sa, NULL);

    sa.sa_flags = 0;
    sa.sa_handler = on_alarm;
    sigaction(SIGALRM, &sa, NULL);

    /* PID 1 is never ended by SIGTERM. The shutdown units rely on this to skip it. */
    signal(SIGTERM, SIG_IGN);
}

/* In a forked child: empty mask and default dispositions, but SIGTERM stays ignored. */
static void reset_child_signals(void)
{
    sigset_t none;
    int sig;

    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    for (sig = 1; sig < NSIG; sig++) {
        if (sig != SIGKILL && sig != SIGSTOP)
            signal(sig, SIG_DFL);
    }
    signal(SIGTERM, SIG_IGN);
}

static int cmp_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void free_names(char **v, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++)
        free(v[i]);
    free(v);
}

/*
 * The *.uinit names in the shutdown directory, sorted. A missing directory is
 * an empty list. Returns 0, or -1 with errno set.
 */
static int list_shutdown_units(const struct uinit_ctx *ctx, char ***out, size_t *nout)
{
    char *dir = uinit_path_under(ctx->root, UINIT_SHUTDOWN_PATH);
    DIR *d;
    struct dirent *de;
    char **v = NULL;
    size_t n = 0, cap = 0;

    *out = NULL;
    *nout = 0;
    if (!dir) {
        errno = ENOMEM;
        return -1;
    }
    d = opendir(dir);
    if (!d) {
        int e = errno;

        free(dir);
        if (e == ENOENT)
            return 0;
        errno = e;
        return -1;
    }
    free(dir);

    while ((de = readdir(d)) != NULL) {
        size_t len = strlen(de->d_name);
        char *name;

        if (len < 7 || strcmp(de->d_name + len - 6, ".uinit") != 0)
            continue;
        if (n == cap) {
            size_t ncap = cap ? cap * 2 : 16;
            char **nv = realloc(v, ncap * sizeof *v);

            if (!nv)
                goto nomem;
            v = nv;
            cap = ncap;
        }
        name = strdup(de->d_name);
        if (!name)
            goto nomem;
        v[n++] = name;
    }
    closedir(d);
    if (n > 1)
        qsort(v, n, sizeof *v, cmp_names);
    *out = v;
    *nout = n;
    return 0;

nomem:
    closedir(d);
    free_names(v, n);
    errno = ENOMEM;
    return -1;
}

/* Runs every shutdown unit in name order. Returns 0 when all succeeded. */
static int run_shutdown_units(struct uinit_ctx *ctx)
{
    char **names;
    size_t n, i;
    int failed = 0;

    if (list_shutdown_units(ctx, &names, &n) < 0) {
        uinit_log("cannot read %s: %s", UINIT_SHUTDOWN_PATH, strerror(errno));
        return 1;
    }
    uinit_debug("running %zu shutdown unit(s)", n);
    for (i = 0; i < n; i++) {
        char *path = NULL;

        if (asprintf(&path, "%s/%s", UINIT_SHUTDOWN_PATH, names[i]) < 0) {
            uinit_log("out of memory");
            failed = 1;
            break;
        }
        /* An exit mode in one unit must not end the next unit before it starts. */
        ctx->exit_requested = 0;
        if (uinit_run_unit(ctx, path) < 0) {
            uinit_log("shutdown unit %s failed", path);
            failed = 1;
        }
        ctx->exit_requested = 0;
        free(path);
    }
    free_names(names, n);
    return failed;
}

static char *decode_mountpoint(const char *encoded)
{
    size_t n = strlen(encoded);
    char *decoded = malloc(n + 1);
    char *out;
    const char *in;

    if (!decoded)
        return NULL;
    out = decoded;
    for (in = encoded; *in; ) {
        if (in[0] == '\\' && in[1] && in[2] && in[3] &&
            in[1] >= '0' && in[1] <= '7' &&
            in[2] >= '0' && in[2] <= '7' && in[3] >= '0' && in[3] <= '7') {
            unsigned char c = (unsigned char)((in[1] - '0') * 64 +
                                               (in[2] - '0') * 8 + (in[3] - '0'));

            *out++ = (char)c;
            in += 4;
        } else {
            *out++ = *in++;
        }
    }
    *out = '\0';
    return decoded;
}

/* Mountpoints below these trees are intentionally left for the kernel. */
static int protected_mountpoint(const char *path)
{
    static const char *const roots[] = { "/", "/dev", "/proc", "/sys", "/vendor" };
    size_t i;

    for (i = 0; i < sizeof roots / sizeof roots[0]; i++) {
        size_t n = strlen(roots[i]);

        if (strcmp(path, roots[i]) == 0)
            return 1;
        if (n > 1 && strncmp(path, roots[i], n) == 0 && path[n] == '/')
            return 1;
    }
    return 0;
}

static char *mountpoint_from_mountinfo(char *line)
{
    char *save = NULL;
    char *field = strtok_r(line, " ", &save);
    int i;

    /* mountinfo fields 1-4 precede the mountpoint in field 5. */
    for (i = 0; i < 4 && field; i++)
        field = strtok_r(NULL, " ", &save);
    return field ? decode_mountpoint(field) : NULL;
}

static int compare_mountpoints(const void *a, const void *b)
{
    const char *left = *(char *const *)a;
    const char *right = *(char *const *)b;
    size_t llen = strlen(left), rlen = strlen(right);

    if (llen != rlen)
        return llen > rlen ? -1 : 1;
    return strcmp(left, right);
}

/*
 * Uses a mountinfo FD opened before shutdown units run, so cleanup still works
 * if a unit unmounts /proc. Mounts below the protected roots are preserved;
 * all other mountpoints are attempted deepest-first, with lazy detach as the
 * fallback for mounts still busy at shutdown.
 */
static void unmount_remaining_filesystems(int mountinfo_fd)
{
    FILE *fp;
    char *line = NULL;
    size_t linecap = 0, n = 0, cap = 0, i;
    char **mountpoints = NULL;
    ssize_t len;
    int fd;

    if (mountinfo_fd < 0) {
        uinit_log("cannot sweep remaining filesystems: /proc/self/mountinfo was unavailable");
        return;
    }
    fd = dup(mountinfo_fd);
    if (fd < 0 || lseek(fd, 0, SEEK_SET) < 0 || (fp = fdopen(fd, "r")) == NULL) {
        int saved = errno;

        if (fd >= 0)
            close(fd);
        uinit_log("cannot read mount table for shutdown cleanup: %s", strerror(saved));
        return;
    }
    while ((len = getline(&line, &linecap, fp)) >= 0) {
        char *path;

        (void)len;
        path = mountpoint_from_mountinfo(line);
        if (!path) {
            uinit_log("cannot decode a mountpoint during shutdown cleanup");
            continue;
        }
        if (n == cap) {
            size_t next = cap ? cap * 2 : 32;
            char **grown = realloc(mountpoints, next * sizeof *mountpoints);

            if (!grown) {
                free(path);
                uinit_log("out of memory while listing shutdown mountpoints");
                break;
            }
            mountpoints = grown;
            cap = next;
        }
        mountpoints[n++] = path;
    }
    if (ferror(fp))
        uinit_log("error reading mount table during shutdown cleanup: %s", strerror(errno));
    free(line);
    fclose(fp);

    if (n > 1)
        qsort(mountpoints, n, sizeof *mountpoints, compare_mountpoints);
    uinit_log("unmounting remaining filesystems except /dev, /proc, /sys, /vendor, and /");
    for (i = 0; i < n; i++) {
        int saved;

        if (protected_mountpoint(mountpoints[i])) {
            free(mountpoints[i]);
            continue;
        }
        if (umount2(mountpoints[i], 0) == 0) {
            uinit_debug("unmounted %s", mountpoints[i]);
        } else {
            saved = errno;
            if ((saved == EINVAL || saved == ENOENT)) {
                uinit_debug("mountpoint %s was already unmounted", mountpoints[i]);
            } else if (umount2(mountpoints[i], MNT_DETACH) == 0) {
                uinit_log("lazy-unmounted busy filesystem %s", mountpoints[i]);
            } else {
                uinit_log("cannot unmount %s: %s", mountpoints[i], strerror(errno));
            }
        }
        free(mountpoints[i]);
    }
    free(mountpoints);
}

/*
 * Ends the system, or in a staged root just returns 0. Returns -1 when the
 * kernel refused the request.
 */
static int finish_shutdown(const struct uinit_ctx *ctx, int kind, int mountinfo_fd)
{
    const char *what = (kind == REQ_REBOOT) ? "reboot" : "power off";

    if (!ctx->root[0])
        sync();
    unmount_remaining_filesystems(mountinfo_fd);
    if (mountinfo_fd >= 0)
        close(mountinfo_fd);
    if (ctx->root[0]) {
        uinit_log("staged root: not calling reboot(2) to %s; exiting with status 0", what);
        return 0;
    }
    uinit_log("%s", (kind == REQ_REBOOT) ? "rebooting" : "powering off");
    reboot((kind == REQ_REBOOT) ? RB_AUTOBOOT : RB_POWER_OFF);
    uinit_log("kernel refused to %s: %s", what, strerror(errno));
    return -1;
}

/*
 * Waits up to UINIT_SHUTDOWN_TIMEOUT seconds for the shutdown runner, then
 * performs final filesystem cleanup. Signals are blocked by the caller;
 * waitmask is the mask to sleep with, in which they are not blocked.
 */
static int shutdown_sequence(struct uinit_ctx *ctx, int kind, const sigset_t *waitmask)
{
    pid_t runner;
    int runner_done = 0, runner_status = 0;
    int mountinfo_fd = open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);

    uinit_log("%s requested", (kind == REQ_REBOOT) ? "reboot" : "power off");
    shutting_down = 1;
    reap_ended();
    term_boot_processes();

    alarm_fired = 0;
    fflush(NULL);
    alarm(UINIT_SHUTDOWN_TIMEOUT);
    runner = fork();
    if (runner < 0) {
        uinit_log("cannot start the shutdown units: %s", strerror(errno));
        alarm(0);
        return finish_shutdown(ctx, kind, mountinfo_fd);
    }
    if (runner == 0) {
        if (mountinfo_fd >= 0)
            close(mountinfo_fd);
        reset_child_signals();
        _exit(run_shutdown_units(ctx) ? 1 : 0);
    }

    for (;;) {
        pid_t pid;
        int status;

        while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
            uinit_untrack_child(pid);
            if (pid == runner) {
                runner_done = 1;
                runner_status = status;
            }
        }
        if (runner_done || alarm_fired)
            break;
        sigsuspend(waitmask);
    }
    alarm(0);

    if (!runner_done) {
        uinit_log("shutdown units did not finish within %d seconds; running final filesystem cleanup",
                  UINIT_SHUTDOWN_TIMEOUT);
    } else if (WIFEXITED(runner_status) && WEXITSTATUS(runner_status) == 0) {
        uinit_log("shutdown units finished");
    } else {
        uinit_log("shutdown units finished with errors");
    }
    return finish_shutdown(ctx, kind, mountinfo_fd);
}

/*
 * PID 1 supervision. Reaps children and waits for a shutdown request. On a
 * device this never returns: the kernel ends the system. In a staged root it
 * returns after the shutdown.
 */
void uinit_supervise(struct uinit_ctx *ctx)
{
    sigset_t block, old;

    sigemptyset(&block);
    sigaddset(&block, UINIT_SIG_POWEROFF);
    sigaddset(&block, UINIT_SIG_REBOOT);
    sigaddset(&block, SIGCHLD);
    sigaddset(&block, SIGALRM);
    sigprocmask(SIG_BLOCK, &block, &old);

    for (;;) {
        /*
         * Signals are blocked here, so a child or request that arrives after
         * this check still wakes sigsuspend().
         */
        reap_ended();
        if (request != REQ_NONE) {
            int kind = request;

            request = REQ_NONE;
            if (shutdown_sequence(ctx, kind, &old) == 0)
                return;
            /* The kernel refused. Forget this request and any repeat, and keep supervising. */
            request = REQ_NONE;
            shutting_down = 0;
            uinit_log("staying up as PID 1 because the kernel refused the request");
        }
        sigsuspend(&old);
    }
}

/*
 * --check: every shutdown unit must parse. A missing directory is fine.
 * Returns 0, or -1 when a unit has an error.
 */
int uinit_check_shutdown(const struct uinit_ctx *ctx)
{
    char **names;
    size_t n, i;
    int bad = 0;

    if (list_shutdown_units(ctx, &names, &n) < 0) {
        uinit_log("cannot read %s: %s", UINIT_SHUTDOWN_PATH, strerror(errno));
        return -1;
    }
    for (i = 0; i < n; i++) {
        char *path = NULL;
        struct uinit_unit unit;
        char err[UINIT_ERRLEN];

        if (asprintf(&path, "%s/%s", UINIT_SHUTDOWN_PATH, names[i]) < 0) {
            bad = 1;
            break;
        }
        if (uinit_parse_file(ctx, path, &unit, err, sizeof err) < 0) {
            uinit_log("%s", err);
            bad = 1;
        } else {
            uinit_unit_free(&unit);
        }
        free(path);
    }
    free_names(names, n);
    return bad ? -1 : 0;
}
