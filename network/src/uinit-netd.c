/*
 * uinit-netd - placeholder for the Urados network manager.
 *
 * This executable deliberately does not configure links, addresses, routes,
 * or wireless devices yet. Keep it a foreground service when implementation
 * begins so Uinit can supervise it directly.
 */
#include <stdio.h>
#include <string.h>

#define UINIT_NETD_VERSION "0.1.0-skeleton"

static void usage(FILE *out)
{
    fprintf(out, "Usage: uinit-netd [--help] [--version]\n");
}

int main(int argc, char **argv)
{
    int i;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(stdout);
            return 0;
        }
        if (!strcmp(argv[i], "--version")) {
            puts("uinit-netd " UINIT_NETD_VERSION);
            return 0;
        }
        usage(stderr);
        return 64;
    }

    fprintf(stderr,
            "uinit-netd: network management is not implemented in this skeleton\n");
    return 78;
}
