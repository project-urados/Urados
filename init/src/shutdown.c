/*
 * shutdown.c - asks uinit, the PID 1 init, to shut the system down.
 *
 *   shutdown [-p]    power off (the default)
 *   shutdown -r      reboot
 *   shutdown -h      print usage
 *
 * shutdown sends SIGUSR1 (power off) or SIGUSR2 (reboot) to PID 1 and returns
 * at once. uinit then stops the boot, sends SIGTERM to the processes its boot
 * units started, runs the units in /urados/etc/urados/init/shutdown in name
 * order within 10 seconds, and calls reboot(2). shutdown does not wait for that.
 *
 * shutdown refuses to run unless PID 1 is named "uinit", so it cannot signal
 * some other init by mistake. Only root may signal PID 1.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

#include "uinit.h"

static void usage(FILE *f)
{
    fprintf(f, "usage: shutdown [-p | -r]\n"
               "  -p   power off (default)\n"
               "  -r   reboot\n");
}

/* 1 when PID 1 is uinit, 0 when it is something else, -1 when it cannot be read. */
static int pid1_is_uinit(void)
{
    char comm[64];
    FILE *f = fopen("/proc/1/comm", "r");
    int ok = 0;

    if (!f)
        return -1;
    if (fgets(comm, sizeof comm, f)) {
        comm[strcspn(comm, "\n")] = '\0';
        ok = strcmp(comm, "uinit") == 0;
    }
    fclose(f);
    return ok;
}

int main(int argc, char **argv)
{
    int sig = UINIT_SIG_POWEROFF;
    const char *what = "power off";
    int is_uinit;
    int i;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-p")) {
            sig = UINIT_SIG_POWEROFF;
            what = "power off";
        } else if (!strcmp(argv[i], "-r")) {
            sig = UINIT_SIG_REBOOT;
            what = "reboot";
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(stdout);
            return 0;
        } else {
            usage(stderr);
            return 2;
        }
    }

    is_uinit = pid1_is_uinit();
    if (is_uinit < 0) {
        fprintf(stderr, "shutdown: cannot read /proc/1/comm: %s\n", strerror(errno));
        return 1;
    }
    if (!is_uinit) {
        fprintf(stderr, "shutdown: PID 1 is not uinit; refusing to signal it\n");
        return 1;
    }

    if (kill(1, sig) != 0) {
        fprintf(stderr, "shutdown: cannot ask uinit to %s: %s\n", what, strerror(errno));
        return 1;
    }
    fprintf(stderr, "shutdown: asked uinit to %s\n", what);
    return 0;
}
