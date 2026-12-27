/*
 * main.c - uinit entry point.
 *
 *   uinit [--root DIR] [--check] [-v]
 *
 *   --root DIR  Read everything from DIR instead of /. For development and tests.
 *   --check     Parse the id file and every reachable unit, and run nothing.
 *   -v          Trace each unit, mount and command.
 *
 * Outside PID 1, uinit exits 0 when the entry unit succeeded, 1 when it failed,
 * and with the status of an exec mode=exit or mode=exit-nonzero command when
 * one of those ended the boot.
 *
 * As PID 1, uinit never exits. Exiting PID 1 panics the kernel, so after the
 * boot it reaps orphaned processes until the shutdown tool asks for a shutdown.
 * Then it stops the boot's processes, runs the shutdown units, unmounts
 * remaining filesystems except /, /dev, /proc, /sys, and /vendor, and calls
 * reboot(2). A staged root (--root) returns 0 instead of calling reboot(2).
 * See pid1.c.
 */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "uinit.h"

static void usage(FILE *f)
{
    fprintf(f, "usage: uinit [--root DIR] [--check] [-v]\n");
}

int main(int argc, char **argv)
{
    struct uinit_ctx ctx;
    char err[UINIT_ERRLEN];
    char *idpath;
    const char *root = "";
    size_t len;
    int pid1 = (getpid() == 1);
    int rc = 0;
    int i;

    memset(&ctx, 0, sizeof ctx);
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--root") && i + 1 < argc)
            root = argv[++i];
        else if (!strncmp(argv[i], "--root=", 7))
            root = argv[i] + 7;
        else if (!strcmp(argv[i], "--check"))
            ctx.check_only = 1;
        else if (!strcmp(argv[i], "-v"))
            uinit_verbose = 1;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(stdout);
            return 0;
        } else {
            usage(stderr);
            return 2;
        }
    }

    /* Keep the root without a trailing slash. "/" becomes "", which is the device root. */
    len = strlen(root);
    if (len >= sizeof ctx.root) {
        uinit_log("--root path is too long");
        return 2;
    }
    memcpy(ctx.root, root, len + 1);
    while (len > 0 && ctx.root[len - 1] == '/')
        ctx.root[--len] = '\0';

    /* Installed before the boot, so a shutdown request during the boot is not lost. */
    if (pid1 && !ctx.check_only)
        uinit_pid1_signals();

    idpath = uinit_path_under(ctx.root, UINIT_ID_PATH);
    if (!idpath) {
        uinit_log("out of memory");
        rc = 1;
    } else if (uinit_load_ident(idpath, &ctx.id, err, sizeof err) < 0) {
        uinit_log("%s", err);
        rc = 1;
    } else {
        uinit_log("starting %s %s (%s)", ctx.id.name, ctx.id.version, ctx.id.channel);
        if (uinit_run_unit(&ctx, UINIT_ENTRY_PATH) < 0) {
            if (!uinit_shutdown_pending())
                uinit_log("boot failed");
            rc = 1;
        }
        /* --check also validates the shutdown units, which the boot does not run. */
        if (ctx.check_only && uinit_check_shutdown(&ctx) < 0)
            rc = 1;
    }
    free(idpath);

    /* An exec mode=exit* ends the boot with its own status, which overrides the boot result. */
    if (ctx.exit_requested) {
        rc = ctx.exit_code;
        if (!pid1 || ctx.check_only)
            uinit_log("exiting with status %d", rc);
    }

    if (pid1 && !ctx.check_only) {
        if (rc)
            uinit_log("staying up as PID 1 to reap processes (status %d)", rc);
        uinit_supervise(&ctx);
        /*
         * Only a staged root gets here, after a completed shutdown. On a device
         * the kernel ends the system. The boot's own failure, if any, was logged above.
         */
        return 0;
    }
    return rc;
}
