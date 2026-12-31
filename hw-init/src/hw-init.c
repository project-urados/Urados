#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <getopt.h>
#include <limits.h>
#include <linux/netlink.h>
#include <linux/limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#define HW_VERSION "0.1.0"
#define DEFAULT_MODULE_ROOT "/"
#define DEFAULT_FIRMWARE_PARAM "/sys/module/firmware_class/parameters/path"
#define DEFAULT_MODPROBE "/sbin/modprobe"
#define DEFAULT_CONFIG "/etc/hw-modules.conf"
#define MAX_CONFIG_LINE 4096
#define MAX_ALIAS 4096
#define MAX_FW_PATH 255
#define MAX_ARGUMENTS 16
#define UDEV_BUFFER 65536

static const char *const default_scan_roots[] = {
    "/sys/devices",  /* physical device hierarchy */
    "/sys/bus",      /* bus views and less common bus types */
    "/sys/class",    /* class devices */
    "/sys/block",    /* block devices */
    "/sys/dev",      /* device-number views */
    "/sys/firmware", /* firmware/platform-created devices */
    "/sys/kernel",   /* kernel-created hardware interfaces */
};

struct options {
    const char *module_root;
    const char *firmware_path;
    const char *firmware_param;
    const char *sysfs_root;
    const char *modprobe;
    const char *config;
    bool monitor;
    bool strict_scan;
    bool check_only;
};

struct string_list {
    char **items;
    size_t count;
    size_t capacity;
};

struct module_request {
    char *name;
    bool required;
};

struct module_list {
    struct module_request *items;
    size_t count;
    size_t capacity;
};

static volatile sig_atomic_t stop_requested;

static void log_line(const char *level, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "hw-init: %s: ", level);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void on_signal(int signo)
{
    (void)signo;
    stop_requested = 1;
}

static void usage(FILE *out, const char *program)
{
    fprintf(out,
        "usage: %s [OPTIONS]\n\n"
        "Initialize kernel hardware drivers and firmware.\n\n"
        "  -m, --module-root DIR  root containing modules or lib/modules (default /);\n"
        "                         BusyBox modprobe is run inside this root\n"
        "  -f, --firmware PATH    write firmware_class.path before loading modules\n"
        "  -p, --firmware-param FILE\n"
        "                         firmware_class.path parameter (default %s)\n"
        "  -s, --sysfs-root DIR   one hardware tree to scan (default: all of:\n"
        "                         /sys/devices, /sys/bus, /sys/class,\n"
        "                         /sys/block, /sys/dev, /sys/firmware, /sys/kernel)\n"
        "  -M, --modprobe FILE    modprobe executable (default %s)\n"
        "  -c, --config FILE      required/optional module configuration\n"
        "                         (default %s; missing is allowed)\n"
        "  -w, --monitor          monitor kernel uevents after the initial scan\n"
        "  --strict-scan          fail if any discovered alias cannot be loaded\n"
        "  -n, --check            validate paths and configuration only\n"
        "  -V, --version          print version\n"
        "  -h, --help             show this help\n\n"
        "Configuration lines use: required MODULE or optional MODULE.\n",
        program, DEFAULT_FIRMWARE_PARAM, DEFAULT_MODPROBE,
        DEFAULT_CONFIG);
}

static int list_reserve(struct string_list *list, size_t extra)
{
    size_t needed, capacity;
    char **grown;

    if (extra > SIZE_MAX - list->count)
        return -1;
    needed = list->count + extra;
    if (needed <= list->capacity)
        return 0;
    capacity = list->capacity ? list->capacity * 2 : 64;
    while (capacity < needed) {
        if (capacity > SIZE_MAX / 2)
            return -1;
        capacity *= 2;
    }
    grown = realloc(list->items, capacity * sizeof(*grown));
    if (!grown)
        return -1;
    list->items = grown;
    list->capacity = capacity;
    return 0;
}

static bool list_contains(const struct string_list *list, const char *value)
{
    for (size_t i = 0; i < list->count; i++)
        if (strcmp(list->items[i], value) == 0)
            return true;
    return false;
}

static int list_add(struct string_list *list, const char *value)
{
    char *copy;

    if (list_contains(list, value))
        return 0;
    if (list_reserve(list, 1) != 0)
        return -1;
    copy = strdup(value);
    if (!copy)
        return -1;
    list->items[list->count++] = copy;
    return 0;
}

static void list_free(struct string_list *list)
{
    for (size_t i = 0; i < list->count; i++)
        free(list->items[i]);
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int module_reserve(struct module_list *list, size_t extra)
{
    size_t needed, capacity;
    struct module_request *grown;

    if (extra > SIZE_MAX - list->count)
        return -1;
    needed = list->count + extra;
    if (needed <= list->capacity)
        return 0;
    capacity = list->capacity ? list->capacity * 2 : 16;
    while (capacity < needed) {
        if (capacity > SIZE_MAX / 2)
            return -1;
        capacity *= 2;
    }
    grown = realloc(list->items, capacity * sizeof(*grown));
    if (!grown)
        return -1;
    list->items = grown;
    list->capacity = capacity;
    return 0;
}

static int module_add(struct module_list *list, const char *name, bool required)
{
    char *copy;

    if (!name || !*name || strchr(name, '/') || strlen(name) >= NAME_MAX) {
        errno = EINVAL;
        return -1;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->items[i].name, name) == 0) {
            if (required)
                list->items[i].required = true;
            return 0;
        }
    }
    if (module_reserve(list, 1) != 0)
        return -1;
    copy = strdup(name);
    if (!copy)
        return -1;
    list->items[list->count++] = (struct module_request){copy, required};
    return 0;
}

static void module_free(struct module_list *list)
{
    for (size_t i = 0; i < list->count; i++)
        free(list->items[i].name);
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static char *trim(char *text)
{
    char *end;
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n')
        text++;
    end = text + strlen(text);
    while (end > text && (end[-1] == ' ' || end[-1] == '\t' ||
                          end[-1] == '\r' || end[-1] == '\n'))
        *--end = '\0';
    return text;
}

static int read_config(const char *path, struct module_list *modules)
{
    FILE *file;
    char line[MAX_CONFIG_LINE];
    unsigned long line_number = 0;

    file = fopen(path, "r");
    if (!file) {
        if (errno == ENOENT)
            return 0;
        log_line("error", "cannot open config %s: %s", path, strerror(errno));
        return -1;
    }
    while (fgets(line, sizeof(line), file)) {
        char *text, *space, *kind, *name;
        bool required;

        line_number++;
        if (!strchr(line, '\n') && !feof(file)) {
            log_line("error", "%s:%lu: line is too long", path, line_number);
            fclose(file);
            return -1;
        }
        text = trim(line);
        if (!*text || *text == '#')
            continue;
        space = text;
        while (*space && *space != ' ' && *space != '\t')
            space++;
        if (!*space) {
            log_line("error", "%s:%lu: expected required or optional MODULE",
                     path, line_number);
            fclose(file);
            return -1;
        }
        *space++ = '\0';
        kind = text;
        name = trim(space);
        required = strcmp(kind, "required") == 0;
        if (!required && strcmp(kind, "optional") != 0) {
            log_line("error", "%s:%lu: unknown module policy '%s'",
                     path, line_number, kind);
            fclose(file);
            return -1;
        }
        if (module_add(modules, name, required) != 0) {
            log_line("error", "%s:%lu: invalid module '%s'",
                     path, line_number, name);
            fclose(file);
            return -1;
        }
    }
    if (ferror(file)) {
        log_line("error", "cannot read config %s: %s", path, strerror(errno));
        fclose(file);
        return -1;
    }
    fclose(file);
    return 0;
}

static int path_is_directory(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
        return -1;
    return 0;
}

static int kernel_release(char *release, size_t capacity)
{
    struct utsname info;
    if (uname(&info) != 0) {
        log_line("error", "uname: %s", strerror(errno));
        return -1;
    }
    if (strlen(info.release) >= capacity) {
        log_line("error", "kernel release is too long");
        return -1;
    }
    strcpy(release, info.release);
    return 0;
}

static int write_firmware_path(const struct options *options)
{
    char readback[MAX_FW_PATH + 2];
    size_t length;
    ssize_t written, read_count;
    int fd;

    if (!options->firmware_path)
        return 0;
    length = strlen(options->firmware_path);
    if (length == 0 || length > MAX_FW_PATH) {
        log_line("error", "firmware path must contain 1..%d bytes", MAX_FW_PATH);
        return -1;
    }
    if (path_is_directory(options->firmware_path) != 0) {
        log_line("error", "firmware path is not a directory: %s",
                 options->firmware_path);
        return -1;
    }
    fd = open(options->firmware_param, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        log_line("error", "cannot open firmware parameter %s: %s",
                 options->firmware_param, strerror(errno));
        return -1;
    }
    written = write(fd, options->firmware_path, length);
    if (written != (ssize_t)length) {
        log_line("error", "cannot set firmware path %s: %s",
                 options->firmware_param,
                 written < 0 ? strerror(errno) : "short write");
        close(fd);
        return -1;
    }
    if (close(fd) != 0) {
        log_line("error", "cannot close firmware parameter: %s", strerror(errno));
        return -1;
    }
    fd = open(options->firmware_param, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        log_line("error", "cannot read back firmware parameter: %s", strerror(errno));
        return -1;
    }
    read_count = read(fd, readback, sizeof(readback) - 1);
    close(fd);
    if (read_count < 0) {
        log_line("error", "cannot read back firmware parameter: %s", strerror(errno));
        return -1;
    }
    readback[read_count] = '\0';
    if (read_count > 0 && readback[read_count - 1] == '\n')
        readback[--read_count] = '\0';
    if (strcmp(readback, options->firmware_path) != 0) {
        log_line("error", "firmware path read back as '%s', expected '%s'",
                 readback, options->firmware_path);
        return -1;
    }
    log_line("info", "firmware search path is %s", options->firmware_path);
    return 0;
}

static int run_modprobe(const struct options *options, const char *module_or_alias)
{
    char *argv[MAX_ARGUMENTS];
    const char *program_name;
    bool direct_busybox;
    int argc = 0;
    pid_t pid;
    int status;

    program_name = strrchr(options->modprobe, '/');
    program_name = program_name ? program_name + 1 : options->modprobe;
    direct_busybox = strcmp(program_name, "busybox") == 0;
    argv[argc++] = direct_busybox ? (char *)"modprobe" : (char *)options->modprobe;
    argv[argc++] = (char *)module_or_alias;
    argv[argc] = NULL;

    pid = fork();
    if (pid < 0) {
        log_line("error", "fork for modprobe: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        int nullfd = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (nullfd >= 0) {
            dup2(nullfd, STDIN_FILENO);
            close(nullfd);
        }
        if (strcmp(options->module_root, "/") != 0) {
            if (chroot(options->module_root) != 0 || chdir("/") != 0) {
                dprintf(STDERR_FILENO, "hw-init: cannot enter module root %s: %s\n",
                        options->module_root, strerror(errno));
                _exit(126);
            }
        }
        execv(options->modprobe, argv);
        dprintf(STDERR_FILENO, "hw-init: cannot exec %s: %s\n",
                options->modprobe, strerror(errno));
        _exit(127);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR)
            continue;
        log_line("error", "waitpid for modprobe: %s", strerror(errno));
        return -1;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return 0;
    if (WIFEXITED(status)) {
        log_line("warning", "modprobe failed for %s (exit %d)",
                 module_or_alias, WEXITSTATUS(status));
    } else if (WIFSIGNALED(status)) {
        log_line("warning", "modprobe killed by signal %d for %s",
                 WTERMSIG(status), module_or_alias);
    }
    return 1;
}

static int read_small_file(const char *path, char *buffer, size_t capacity)
{
    int fd;
    ssize_t count;

    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    count = read(fd, buffer, capacity - 1);
    close(fd);
    if (count <= 0)
        return count == 0 ? -1 : -1;
    buffer[count] = '\0';
    while (count > 0 && (buffer[count - 1] == '\n' || buffer[count - 1] == '\r' ||
                         buffer[count - 1] == ' ' || buffer[count - 1] == '\t'))
        buffer[--count] = '\0';
    return count > 0 ? 0 : -1;
}

/*
 * BusyBox modprobe has a smaller and build-time-dependent feature set than
 * kmod. Resolve aliases here so that BusyBox receives a real module name and
 * does not report built-in or unmapped aliases as missing modules.
 *
 * Return values:
 *   0  alias resolved and module_name filled
 *   1  no matching module alias
 *  -1  modules.alias could not be read
 */
static int resolve_module_alias(const char *module_directory, const char *alias,
                                char *module_name, size_t module_capacity)
{
    char path[PATH_MAX];
    char line[MAX_ALIAS + NAME_MAX + 16];
    FILE *file;
    int result;

    result = snprintf(path, sizeof(path), "%s/modules.alias", module_directory);
    if (result < 0 || (size_t)result >= sizeof(path))
        return -1;
    file = fopen(path, "r");
    if (!file)
        return -1;
    while (fgets(line, sizeof(line), file)) {
        char pattern[MAX_ALIAS];
        char module[NAME_MAX];
        int fields;

        fields = sscanf(line, "alias %4095s %255s", pattern, module);
        if (fields != 2)
            continue;
        if (fnmatch(pattern, alias, 0) != 0)
            continue;
        if (strlen(module) >= module_capacity) {
            fclose(file);
            return -1;
        }
        strcpy(module_name, module);
        fclose(file);
        return 0;
    }
    fclose(file);
    return 1;
}

static int scan_tree(const struct options *options, const char *directory,
                     struct string_list *aliases,
                     size_t *failures)
{
    DIR *dir;
    struct dirent *entry;
    char path[PATH_MAX];

    dir = opendir(directory);
    if (!dir) {
        if (errno == ENOENT)
            return 0;
        log_line("warning", "cannot scan %s: %s", directory, strerror(errno));
        return options->strict_scan ? -1 : 0;
    }
    while (!stop_requested && (entry = readdir(dir)) != NULL) {
        struct stat st;
        int result;

        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        result = snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
        if (result < 0 || (size_t)result >= sizeof(path)) {
            log_line("warning", "path too long below %s", directory);
            (*failures)++;
            continue;
        }
        if (lstat(path, &st) != 0)
            continue;
        if (S_ISLNK(st.st_mode))
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (scan_tree(options, path, aliases, failures) != 0) {
                closedir(dir);
                return -1;
            }
            continue;
        }
        if (!S_ISREG(st.st_mode) || strcmp(entry->d_name, "modalias") != 0)
            continue;
        {
            char alias[MAX_ALIAS];
            if (read_small_file(path, alias, sizeof(alias)) != 0)
                continue;
            if (list_add(aliases, alias) != 0) {
                log_line("error", "out of memory recording hardware aliases");
                closedir(dir);
                return -1;
            }
        }
    }
    closedir(dir);
    return 0;
}

static int load_configured_modules(const struct options *options,
                                   const struct module_list *modules)
{
    int failures = 0;
    for (size_t i = 0; i < modules->count; i++) {
        const struct module_request *request = &modules->items[i];
        int result;

        log_line("info", "loading %s module %s",
                 request->required ? "required" : "optional", request->name);
        result = run_modprobe(options, request->name);
        if (result != 0 && request->required)
            failures++;
    }
    return failures ? -1 : 0;
}

static int load_aliases(const struct options *options, const char *module_directory,
                        struct string_list *aliases, bool strict)
{
    int failures = 0;
    bool alias_file_error_logged = false;
    for (size_t i = 0; i < aliases->count; i++) {
        char module_name[NAME_MAX];
        int result;

        result = resolve_module_alias(module_directory, aliases->items[i],
                                       module_name, sizeof(module_name));
        if (result == 1)
            continue;
        if (result < 0) {
            if (!alias_file_error_logged) {
                log_line("warning", "cannot read %s/modules.alias; automatic module alias loading is unavailable",
                         module_directory);
                alias_file_error_logged = true;
            }
            continue;
        }
        log_line("info", "loading driver %s for %s", module_name, aliases->items[i]);
        result = run_modprobe(options, module_name);
        if (result != 0)
            failures++;
    }
    if (failures && strict)
        return -1;
    if (failures)
        log_line("warning", "%d hardware aliases had no loadable driver", failures);
    return 0;
}

static int open_uevent_socket(void)
{
    struct sockaddr_nl address;
    int fd;
    int receive_buffer = 1024 * 1024;

    fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (fd < 0)
        return -1;
    memset(&address, 0, sizeof(address));
    address.nl_family = AF_NETLINK;
    address.nl_pid = (unsigned)getpid();
    address.nl_groups = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer,
                     sizeof(receive_buffer));
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int monitor_uevents(const struct options *options, const char *module_directory)
{
    char buffer[UDEV_BUFFER];
    int fd = open_uevent_socket();

    if (fd < 0) {
        log_line("error", "cannot open kernel uevent socket: %s", strerror(errno));
        return -1;
    }
    log_line("info", "monitoring hardware uevents");
    while (!stop_requested) {
        ssize_t length = recv(fd, buffer, sizeof(buffer) - 1, 0);
        const char *cursor;
        const char *end;
        if (length < 0) {
            if (errno == EINTR)
                continue;
            log_line("error", "uevent receive failed: %s", strerror(errno));
            close(fd);
            return -1;
        }
        buffer[length] = '\0';
        cursor = buffer;
        end = buffer + length;
        while (cursor < end) {
            size_t field_length = strnlen(cursor, (size_t)(end - cursor));
            if (field_length == 0)
                break;
            if (strncmp(cursor, "ACTION=add", field_length) == 0 ||
                strncmp(cursor, "MODALIAS=", 9) == 0) {
                const char *alias = NULL;
                if (strncmp(cursor, "MODALIAS=", 9) == 0)
                    alias = cursor + 9;
                else {
                    const char *scan = cursor + field_length + 1;
                    while (scan < end) {
                        size_t scan_length = strnlen(scan, (size_t)(end - scan));
                        if (strncmp(scan, "MODALIAS=", 9) == 0) {
                            alias = scan + 9;
                            break;
                        }
                        if (scan_length == 0)
                            break;
                        scan += scan_length + 1;
                    }
                }
                if (alias && *alias) {
                    char module_name[NAME_MAX];
                    int result = resolve_module_alias(module_directory, alias,
                                                       module_name, sizeof(module_name));
                    if (result == 0) {
                        log_line("info", "hotplug driver %s for %s", module_name, alias);
                        (void)run_modprobe(options, module_name);
                    }
                }
                break;
            }
            cursor += field_length + 1;
        }
    }
    close(fd);
    return 0;
}

static int parse_options(int argc, char **argv, struct options *options)
{
    static const struct option long_options[] = {
        {"module-root", required_argument, NULL, 'm'},
        {"firmware", required_argument, NULL, 'f'},
        {"firmware-param", required_argument, NULL, 'p'},
        {"sysfs-root", required_argument, NULL, 's'},
        {"modprobe", required_argument, NULL, 'M'},
        {"config", required_argument, NULL, 'c'},
        {"monitor", no_argument, NULL, 'w'},
        {"strict-scan", no_argument, NULL, 1000},
        {"check", no_argument, NULL, 'n'},
        {"version", no_argument, NULL, 'V'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };
    int option;

    while ((option = getopt_long(argc, argv, "m:f:p:s:M:c:wnVh", long_options, NULL)) != -1) {
        switch (option) {
        case 'm': options->module_root = optarg; break;
        case 'f': options->firmware_path = optarg; break;
        case 'p': options->firmware_param = optarg; break;
        case 's': options->sysfs_root = optarg; break;
        case 'M': options->modprobe = optarg; break;
        case 'c': options->config = optarg; break;
        case 'w': options->monitor = true; break;
        case 'n': options->check_only = true; break;
        case 'V': printf("hw-init %s\n", HW_VERSION); exit(0);
        case 'h': usage(stdout, argv[0]); exit(0);
        case 1000: options->strict_scan = true; break;
        default: usage(stderr, argv[0]); return -1;
        }
    }
    if (optind != argc) {
        log_line("error", "unexpected argument '%s'", argv[optind]);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct options options = {
        .module_root = DEFAULT_MODULE_ROOT,
        .firmware_param = DEFAULT_FIRMWARE_PARAM,
        .sysfs_root = NULL,
        .modprobe = DEFAULT_MODPROBE,
        .config = DEFAULT_CONFIG,
    };
    struct module_list modules = {0};
    struct string_list aliases = {0};
    char release[sizeof(((struct utsname *)0)->release)];
    char module_directory[PATH_MAX];
    char module_candidate[PATH_MAX];
    size_t scan_failures = 0;
    int result = 0;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (parse_options(argc, argv, &options) != 0)
        return 2;
    if (path_is_directory(options.module_root) != 0) {
        log_line("error", "module root is not a directory: %s", options.module_root);
        return 1;
    }
    if (kernel_release(release, sizeof(release)) != 0)
        return 1;
    if (snprintf(module_candidate, sizeof(module_candidate), "%s/modules/%s",
                 options.module_root, release) >= (int)sizeof(module_candidate) ||
        path_is_directory(module_candidate) == 0) {
        if (snprintf(module_directory, sizeof(module_directory), "%s", module_candidate) >=
            (int)sizeof(module_directory)) {
            log_line("error", "module directory path is too long");
            return 1;
        }
    } else if (snprintf(module_candidate, sizeof(module_candidate), "%s/lib/modules/%s",
                        options.module_root, release) >= (int)sizeof(module_candidate) ||
               path_is_directory(module_candidate) == 0) {
        if (snprintf(module_directory, sizeof(module_directory), "%s", module_candidate) >=
            (int)sizeof(module_directory)) {
            log_line("error", "module directory path is too long");
            return 1;
        }
    } else {
        log_line("error", "module tree is missing: %s/modules/%s or %s/lib/modules/%s",
                 options.module_root, release, options.module_root, release);
        return 1;
    }
    if (read_config(options.config, &modules) != 0)
        goto fail;
    if (write_firmware_path(&options) != 0)
        goto fail;

    log_line("info", "kernel release %s; module tree %s", release, module_directory);
    if (options.check_only)
        goto done;
    if (load_configured_modules(&options, &modules) != 0)
        goto fail;
    if (options.sysfs_root) {
        if (path_is_directory(options.sysfs_root) != 0) {
            log_line("error", "sysfs root is not a directory: %s", options.sysfs_root);
            goto fail;
        }
        if (scan_tree(&options, options.sysfs_root, &aliases, &scan_failures) != 0)
            goto fail;
    } else {
        size_t available_roots = 0;
        for (size_t i = 0; i < sizeof(default_scan_roots) / sizeof(default_scan_roots[0]); i++) {
            if (path_is_directory(default_scan_roots[i]) != 0)
                continue;
            available_roots++;
            if (scan_tree(&options, default_scan_roots[i], &aliases, &scan_failures) != 0)
                goto fail;
        }
        if (available_roots == 0) {
            log_line("error", "no standard sysfs hardware namespaces are available");
            goto fail;
        }
    }
    log_line("info", "discovered %zu unique hardware aliases", aliases.count);
    if (load_aliases(&options, module_directory, &aliases, options.strict_scan) != 0)
        goto fail;
    if (scan_failures)
        log_line("warning", "%zu sysfs scan entries could not be read", scan_failures);
    if (options.monitor && monitor_uevents(&options, module_directory) != 0)
        goto fail;
    goto done;

fail:
    result = 1;
done:
    list_free(&aliases);
    module_free(&modules);
    return result;
}
