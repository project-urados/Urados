/*
 * pyfake.c - test-only stand-in for the device Python 3 interpreter.
 *
 * The staged test root is a chroot with no Python runtime, so urpkg runs this
 * static binary in its place. It reports exactly what urpkg passed it, so the
 * tests can check the interpreter command line, the identity it runs as, the
 * no_new_privs flag and the environment. It never reads the .pyz as Python.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

extern char **environ;

int main(int argc, char **argv)
{
    char **e;
    int i, fd;

    printf("interp=%s\n", argv[0]);
    printf("argc=%d\n", argc);
    for (i = 1; i < argc; i++)
        printf("argv%d=%s\n", i, argv[i]);
    printf("uid=%u\n", (unsigned)getuid());
    printf("no_new_privs=%d\n", prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0));
    if (argc >= 4) {
        fd = open(argv[3], O_RDONLY);
        printf("entry_%s\n", fd >= 0 ? "readable" : "unreadable");
        if (fd >= 0)
            close(fd);
    }
    for (e = environ; e && *e; e++) {
        char *eq = strchr(*e, '=');

        if (eq)
            printf("env=%.*s\n", (int)(eq - *e), *e);
    }
    return 0;
}
