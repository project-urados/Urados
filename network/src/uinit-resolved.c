/*
 * uinit-resolved - placeholder for the Urados DNS resolver service.
 *
 * This executable deliberately does not read resolver configuration, answer
 * local queries, or manage DNS transport yet. Keep it a foreground service
 * when implementation begins so Uinit can supervise it directly.
 */
#include <stdio.h>
#include <string.h>

#define UINIT_RESOLVED_VERSION "0.1.0-skeleton"

static void usage(FILE *out)
{
    fprintf(out, "Usage: uinit-resolved [--help] [--version]\n");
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
            puts("uinit-resolved " UINIT_RESOLVED_VERSION);
            return 0;
        }
        usage(stderr);
        return 64;
    }

    fprintf(stderr,
            "uinit-resolved: DNS resolution is not implemented in this skeleton\n");
    return 78;
}
