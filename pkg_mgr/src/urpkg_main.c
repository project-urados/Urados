/*
 * urpkg_main.c - command-line entry point for the package manager.
 *
 *   urpkg [--root DIR] [--keys DIR] [--system-keys DIR] install [--system] <source>
 *   urpkg [--root DIR] [--keys DIR] [--system-keys DIR] start <name> [args...]
 *   urpkg [--root DIR] [--keys DIR] [--system-keys DIR] verify [--system] <package.zip>
 *   urpkg [--root DIR] [--keys DIR] [--system-keys DIR] stop [--force] [--timeout SEC] <name>
 *   urpkg [--root DIR] [--keys DIR] [--system-keys DIR] update [--system] [--force] [--timeout SEC] <source>
 *   urpkg [--root DIR] [--keys DIR] [--system-keys DIR] uninstall [--force] [--timeout SEC] <name>
 *
 *   --root DIR         Prefix every device path (staging and tests). Default: /.
 *   --keys DIR         Administrator-installed PEM X.509 CA root certificates (*.crt)
 *                      that sign user apps. Default: <root>/etc/urados/keys.
 *   --system-keys DIR  CA roots that sign system apps. Default: <root>/etc/urados/system-keys.
 *                      These roots never verify user apps, and the user roots never
 *                      verify system apps.
 *   --python PATH      Device Python 3 that runs PyApp .pyz entries. Absolute path;
 *                      execution is checked by the confined child. Default: /urados/bin/python3.
 *   --system           install, verify, update: treat the package as a system app.
 *                      The package must be signed under --system-keys and its signed
 *                      manifest must contain <system>true</system>. System apps run as root.
 *   <source>           A local path or an http(s) URL.
 *   --force            stop/update/uninstall: SIGKILL the app at once, no SIGTERM first.
 *   --timeout SEC      stop/update/uninstall: seconds to wait after SIGTERM before
 *                      SIGKILL (default 5, range 0-600).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "urados_pkg.h"

#define STOP_DEFAULT_TIMEOUT_SEC 5
#define STOP_MAX_TIMEOUT_SEC     600

static void usage(FILE *f)
{
    fputs("usage: urpkg [--root DIR] [--keys DIR] [--system-keys DIR] [--python PATH] <command>\n"
          "  install [--system] <source>   install a signed package (path or http(s) URL)\n"
          "  start <name> [args...]        verify, extract and run an installed app\n"
          "  verify [--system] <package.zip>\n"
          "                                validate its signer certificate chain and signature\n"
          "  stop [--force] [--timeout SEC] <name>\n"
          "                                stop every process of an app (SIGTERM, then SIGKILL)\n"
          "  update [--system] [--force] [--timeout SEC] <source>\n"
          "                                replace an installed app with a newer signed version\n"
          "  uninstall [--force] [--timeout SEC] <name>\n"
          "                                stop an app and remove its account, runtime and data\n",
          f);
}

/*
 * Parses the options that come before an operand. --system is accepted by
 * install, verify and update. --force and --timeout are accepted only when
 * allow_stop is set (stop, update and uninstall). On success *i is advanced past
 * the options. Returns 0, or -1 after the caller prints a usage error.
 */
static int parse_options(int argc, char **argv, int *i, pkg_stop_opts *so, int *system,
                         int allow_stop)
{
    so->force = 0;
    so->timeout_ms = STOP_DEFAULT_TIMEOUT_SEC * 1000;
    *system = 0;

    while (*i < argc && argv[*i][0] == '-') {
        if (strcmp(argv[*i], "--system") == 0) {
            *system = 1;
            (*i)++;
        } else if (allow_stop && strcmp(argv[*i], "--force") == 0) {
            so->force = 1;
            (*i)++;
        } else if (allow_stop && strcmp(argv[*i], "--timeout") == 0 && *i + 1 < argc) {
            char *end = NULL;
            long sec;

            errno = 0;
            sec = strtol(argv[*i + 1], &end, 10);
            if (errno != 0 || end == argv[*i + 1] || *end != '\0' || sec < 0 ||
                sec > STOP_MAX_TIMEOUT_SEC) {
                fprintf(stderr, "urpkg: error: --timeout must be 0-%d seconds\n",
                        STOP_MAX_TIMEOUT_SEC);
                return -1;
            }
            so->timeout_ms = (int)sec * 1000;
            *i += 2;
        } else {
            return -1;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    static char rootbuf[PKG_PATH_MAX];
    static char keysbuf[PKG_PATH_MAX];
    static char syskeysbuf[PKG_PATH_MAX];
    const char *root = "";
    const char *keys = NULL;
    const char *system_keys = NULL;
    const char *python = PKG_PYTHON_DEFAULT;
    const char *cmd;
    pkg_opts o;
    pkg_stop_opts so;
    size_t l;
    int system = 0;
    int i = 1;

    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc)
            root = argv[++i];
        else if (strcmp(argv[i], "--keys") == 0 && i + 1 < argc)
            keys = argv[++i];
        else if (strcmp(argv[i], "--system-keys") == 0 && i + 1 < argc)
            system_keys = argv[++i];
        else if (strcmp(argv[i], "--python") == 0 && i + 1 < argc)
            python = argv[++i];
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(stdout);
            return 0;
        } else {
            usage(stderr);
            return 2;
        }
        i++;
    }
    if (i >= argc) {
        usage(stderr);
        return 2;
    }
    cmd = argv[i++];

    if (root[0] != '\0' && root[0] != '/') {
        fputs("urpkg: error: --root must be an absolute path\n", stderr);
        return 2;
    }
    if (strlen(root) >= sizeof(rootbuf)) {
        fputs("urpkg: error: --root is too long\n", stderr);
        return 2;
    }
    snprintf(rootbuf, sizeof(rootbuf), "%s", root);
    l = strlen(rootbuf);
    while (l > 0 && rootbuf[l - 1] == '/')
        rootbuf[--l] = '\0';
    o.root = rootbuf;

    if (!keys) {
        snprintf(keysbuf, sizeof(keysbuf), "%s%s", rootbuf, PKG_KEYS_SUBDIR);
        keys = keysbuf;
    }
    o.keys_dir = keys;
    if (!system_keys) {
        snprintf(syskeysbuf, sizeof(syskeysbuf), "%s%s", rootbuf, PKG_SYSTEM_KEYS_SUBDIR);
        system_keys = syskeysbuf;
    }
    o.system_keys_dir = system_keys;
    o.python = python;

    if (strcmp(cmd, "install") == 0) {
        if (parse_options(argc, argv, &i, &so, &system, 0) != 0 || i != argc - 1) {
            usage(stderr);
            return 2;
        }
        return pkg_cmd_install(argv[i], system, &o);
    }
    if (strcmp(cmd, "start") == 0) {
        if (i >= argc) {
            usage(stderr);
            return 2;
        }
        return pkg_cmd_start(argv[i], argc - i - 1, argv + i + 1, &o);
    }
    if (strcmp(cmd, "verify") == 0) {
        if (parse_options(argc, argv, &i, &so, &system, 0) != 0 || i != argc - 1) {
            usage(stderr);
            return 2;
        }
        return pkg_cmd_verify(argv[i], system, &o);
    }
    if (strcmp(cmd, "stop") == 0 || strcmp(cmd, "update") == 0 ||
        strcmp(cmd, "uninstall") == 0) {
        /* --system only makes sense for update: stop and uninstall detect the kind. */
        if (parse_options(argc, argv, &i, &so, &system, 1) != 0 || i != argc - 1 ||
            (system && strcmp(cmd, "update") != 0)) {
            usage(stderr);
            return 2;
        }
        if (strcmp(cmd, "stop") == 0)
            return pkg_cmd_stop(argv[i], &so, &o);
        if (strcmp(cmd, "update") == 0)
            return pkg_cmd_update(argv[i], &so, system, &o);
        return pkg_cmd_uninstall(argv[i], &so, &o);
    }
    usage(stderr);
    return 2;
}
