#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <ctype.h>
#include <linux/fs.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define TARGET_UUID "7acb4f71-ff2c-4f5f-9a81-71e4ec4a37c9"
#define DEFAULT_DEVICE "/dev/sda8"
#define DEFAULT_RESERVE_MIB 16
#define SYSFS_SECTOR_BYTES 512ULL
#define OUTPUT_LIMIT 4096

static void usage(FILE *stream, const char *argv0)
{
    fprintf(stream,
            "Usage: %s [--device /dev/sda8] [--reserve-mib N] [--apply]\n"
            "\n"
            "Safely grow the ext4 partition with UUID " TARGET_UUID " toward\n"
            "the end of its disk, retaining N MiB at the end (default: 16).\n"
            "Without --apply, only print the proposed operation. This program\n"
            "never formats, shrinks, moves, or changes the partition start.\n",
            argv0);
}

static int parse_u64(const char *text, uint64_t *value)
{
    char *end = NULL;
    char *digits_end;
    unsigned long long parsed;

    if (text == NULL || *text == '\0' || *text == '-')
        return -1;
    errno = 0;
    parsed = strtoull(text, &end, 10);
    digits_end = end;
    while (end != NULL && isspace((unsigned char)*end))
        end++;
    if (errno != 0 || digits_end == text || *end != '\0')
        return -1;
    *value = (uint64_t)parsed;
    return 0;
}

static int read_u64_file(const char *path, uint64_t *value)
{
    FILE *file = fopen(path, "r");
    char buffer[128];
    int result = -1;

    if (file == NULL) {
        fprintf(stderr, "Cannot read %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (fgets(buffer, sizeof(buffer), file) != NULL &&
        parse_u64(buffer, value) == 0)
        result = 0;
    else
        fprintf(stderr, "Invalid numeric value in %s\n", path);
    fclose(file);
    return result;
}

static int run_capture_blkid(const char *device, char *output, size_t capacity)
{
    int pipefd[2];
    pid_t child;
    size_t used = 0;
    int status;

    if (pipe(pipefd) < 0) {
        fprintf(stderr, "pipe: %s\n", strerror(errno));
        return -1;
    }
    child = fork();
    if (child < 0) {
        fprintf(stderr, "fork: %s\n", strerror(errno));
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (child == 0) {
        int nullfd;
        close(pipefd[0]);
        if (dup2(pipefd[1], STDOUT_FILENO) < 0)
            _exit(126);
        close(pipefd[1]);
        nullfd = open("/dev/null", O_WRONLY);
        if (nullfd >= 0) {
            (void)dup2(nullfd, STDERR_FILENO);
            close(nullfd);
        }
        execlp("blkid", "blkid", "-p", "-o", "export", device,
               (char *)NULL);
        _exit(127);
    }

    close(pipefd[1]);
    while (used + 1 < capacity) {
        ssize_t count = read(pipefd[0], output + used, capacity - used - 1);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0) {
            fprintf(stderr, "read blkid output: %s\n", strerror(errno));
            close(pipefd[0]);
            (void)waitpid(child, &status, 0);
            return -1;
        }
        if (count == 0)
            break;
        used += (size_t)count;
    }
    close(pipefd[0]);
    output[used] = '\0';
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            fprintf(stderr, "waitpid blkid: %s\n", strerror(errno));
            return -1;
        }
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "blkid could not identify %s (is it a block device?)\n",
                device);
        return -1;
    }
    if (used + 1 == capacity) {
        fprintf(stderr, "blkid output exceeded the safety limit\n");
        return -1;
    }
    return 0;
}

static int get_block_identity(const char *device, char *uuid, size_t uuid_size,
                              char *type, size_t type_size)
{
    char output[OUTPUT_LIMIT];
    char *saveptr = NULL;
    char *line;

    if (run_capture_blkid(device, output, sizeof(output)) < 0)
        return -1;
    for (line = strtok_r(output, "\n", &saveptr); line != NULL;
         line = strtok_r(NULL, "\n", &saveptr)) {
        if (strncmp(line, "UUID=", 5) == 0) {
            snprintf(uuid, uuid_size, "%s", line + 5);
        } else if (strncmp(line, "TYPE=", 5) == 0) {
            snprintf(type, type_size, "%s", line + 5);
        }
    }
    if (uuid[0] == '\0' || type[0] == '\0') {
        fprintf(stderr, "blkid did not report both UUID and filesystem type\n");
        return -1;
    }
    return 0;
}

static int run_command(char *const argv[])
{
    pid_t child = fork();
    int status;

    if (child < 0) {
        fprintf(stderr, "fork: %s\n", strerror(errno));
        return -1;
    }
    if (child == 0) {
        execvp(argv[0], argv);
        fprintf(stderr, "Cannot execute %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) {
            fprintf(stderr, "waitpid %s: %s\n", argv[0], strerror(errno));
            return -1;
        }
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "%s failed", argv[0]);
        if (WIFEXITED(status))
            fprintf(stderr, " (exit status %d)", WEXITSTATUS(status));
        fputc('\n', stderr);
        return -1;
    }
    return 0;
}

static int read_partition_geometry(const char *sys_name, uint64_t *start,
                                   uint64_t *size, uint64_t *partno)
{
    char path[PATH_MAX];
    int length;

    length = snprintf(path, sizeof(path), "/sys/class/block/%s/partition", sys_name);
    if (length < 0 || (size_t)length >= sizeof(path) ||
        read_u64_file(path, partno) < 0)
        return -1;
    length = snprintf(path, sizeof(path), "/sys/class/block/%s/start", sys_name);
    if (length < 0 || (size_t)length >= sizeof(path) ||
        read_u64_file(path, start) < 0)
        return -1;
    length = snprintf(path, sizeof(path), "/sys/class/block/%s/size", sys_name);
    if (length < 0 || (size_t)length >= sizeof(path) ||
        read_u64_file(path, size) < 0)
        return -1;
    return 0;
}

static void print_command(const char *program, char *const args[])
{
    size_t i;
    printf("%s", program);
    for (i = 1; args[i] != NULL; i++)
        printf(" %s", args[i]);
    putchar('\n');
}

int main(int argc, char **argv)
{
    const char *device = DEFAULT_DEVICE;
    uint64_t reserve_mib = DEFAULT_RESERVE_MIB;
    int apply = 0;
    int i;
    char *canonical_device = NULL;
    char *sys_path = NULL;
    char uuid[128] = "";
    char type[64] = "";
    char disk_name[NAME_MAX + 1];
    char disk_path[PATH_MAX];
    char sys_name[NAME_MAX + 1];
    char *slash;
    struct stat st;
    int disk_fd = -1;
    int sector_size = 0;
    uint64_t disk_bytes = 0;
    uint64_t sys_start = 0, sys_size = 0, partno = 0;
    uint64_t start_bytes, part_bytes, total_sectors, reserve_bytes, reserve_sectors;
    uint64_t current_start, current_end, target_end, target_bytes;

    /* Never let a caller-controlled PATH select privileged disk utilities. */
    if (setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1) < 0) {
        fprintf(stderr, "Cannot set a trusted utility PATH: %s\n", strerror(errno));
        return 1;
    }

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(stdout, argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--apply") == 0) {
            apply = 1;
        } else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
            device = argv[++i];
        } else if (strcmp(argv[i], "--reserve-mib") == 0 && i + 1 < argc) {
            if (parse_u64(argv[++i], &reserve_mib) < 0 || reserve_mib == 0) {
                fprintf(stderr, "--reserve-mib must be a positive integer\n");
                return 2;
            }
        } else {
            fprintf(stderr, "Unknown or incomplete option: %s\n", argv[i]);
            usage(stderr, argv[0]);
            return 2;
        }
    }

    canonical_device = realpath(device, NULL);
    if (canonical_device == NULL) {
        fprintf(stderr, "Cannot resolve %s: %s\n", device, strerror(errno));
        return 1;
    }
    if (stat(canonical_device, &st) < 0 || !S_ISBLK(st.st_mode)) {
        fprintf(stderr, "%s is not a block device\n", canonical_device);
        free(canonical_device);
        return 1;
    }

    if (get_block_identity(canonical_device, uuid, sizeof(uuid), type, sizeof(type)) < 0)
        goto failure;
    if (strcmp(uuid, TARGET_UUID) != 0) {
        fprintf(stderr, "Refusing: %s has UUID %s, expected %s\n",
                canonical_device, uuid, TARGET_UUID);
        goto failure;
    }
    if (strcmp(type, "ext4") != 0) {
        fprintf(stderr, "Refusing: filesystem type is %s, not ext4\n", type);
        goto failure;
    }

    {
        char dev_link[PATH_MAX];
        int length = snprintf(dev_link, sizeof(dev_link), "/sys/dev/block/%u:%u",
                              major(st.st_rdev), minor(st.st_rdev));
        if (length < 0 || (size_t)length >= sizeof(dev_link)) {
            fprintf(stderr, "Device sysfs path is too long\n");
            goto failure;
        }
        sys_path = realpath(dev_link, NULL);
    }
    if (sys_path == NULL) {
        fprintf(stderr, "Cannot resolve the device's sysfs entry: %s\n", strerror(errno));
        goto failure;
    }
    slash = strrchr(sys_path, '/');
    if (slash == NULL || strlen(slash + 1) >= sizeof(sys_name)) {
        fprintf(stderr, "Cannot determine partition name from sysfs\n");
        goto failure;
    }
    snprintf(sys_name, sizeof(sys_name), "%s", slash + 1);
    slash[0] = '\0';
    slash = strrchr(sys_path, '/');
    if (slash == NULL || strlen(slash + 1) >= sizeof(disk_name)) {
        fprintf(stderr, "Cannot determine parent disk from sysfs\n");
        goto failure;
    }
    snprintf(disk_name, sizeof(disk_name), "%s", slash + 1);
    if (read_partition_geometry(sys_name, &sys_start, &sys_size, &partno) < 0)
        goto failure;
    if (partno == 0 || sys_size == 0) {
        fprintf(stderr, "Invalid partition geometry\n");
        goto failure;
    }

    if (snprintf(disk_path, sizeof(disk_path), "/dev/%s", disk_name) >= (int)sizeof(disk_path)) {
        fprintf(stderr, "Parent disk path is too long\n");
        goto failure;
    }
    disk_fd = open(disk_path, O_RDONLY | O_CLOEXEC);
    if (disk_fd < 0) {
        fprintf(stderr, "Cannot open parent disk %s: %s\n", disk_path, strerror(errno));
        goto failure;
    }
    if (ioctl(disk_fd, BLKSSZGET, &sector_size) < 0 ||
        ioctl(disk_fd, BLKGETSIZE64, &disk_bytes) < 0) {
        fprintf(stderr, "Cannot read disk geometry: %s\n", strerror(errno));
        goto failure;
    }
    if (sector_size <= 0 || disk_bytes == 0 ||
        reserve_mib > UINT64_MAX / (1024ULL * 1024ULL)) {
        fprintf(stderr, "Disk geometry or reserve size is invalid\n");
        goto failure;
    }
    total_sectors = disk_bytes / (uint64_t)sector_size;
    reserve_bytes = reserve_mib * 1024ULL * 1024ULL;
    reserve_sectors = reserve_bytes / (uint64_t)sector_size;
    if (reserve_bytes % (uint64_t)sector_size != 0)
        reserve_sectors++;
    if (total_sectors <= reserve_sectors + 1) {
        fprintf(stderr, "Requested reserve leaves no room for a partition\n");
        goto failure;
    }
    if (sys_start > UINT64_MAX / SYSFS_SECTOR_BYTES ||
        sys_size > UINT64_MAX / SYSFS_SECTOR_BYTES) {
        fprintf(stderr, "Partition geometry overflows byte calculations\n");
        goto failure;
    }
    start_bytes = sys_start * SYSFS_SECTOR_BYTES;
    part_bytes = sys_size * SYSFS_SECTOR_BYTES;
    if (start_bytes % (uint64_t)sector_size != 0 ||
        part_bytes % (uint64_t)sector_size != 0 ||
        start_bytes / (uint64_t)sector_size + part_bytes / (uint64_t)sector_size > total_sectors) {
        fprintf(stderr, "Partition geometry is inconsistent with the parent disk\n");
        goto failure;
    }
    current_start = start_bytes / (uint64_t)sector_size;
    current_end = current_start + part_bytes / (uint64_t)sector_size - 1;
    target_end = total_sectors - reserve_sectors - 1;
    printf("Device: %s (UUID %s, ext4), parent disk: %s\n",
           canonical_device, uuid, disk_path);
    printf("Partition %" PRIu64 ": start sector %" PRIu64 ", current end sector %" PRIu64
           ", target end sector %" PRIu64 " (reserve: %" PRIu64 " MiB)\n",
           partno, current_start, current_end, target_end, reserve_mib);

    if (target_end <= current_end) {
        puts("No partition growth is needed; leaving the disk unchanged.");
        free(sys_path);
        free(canonical_device);
        close(disk_fd);
        return 0;
    }

    if (!apply) {
        char partno_text[32], end_text[64];
        char *parted_args[] = {"parted", "--script", disk_path, "unit", "s",
                               "resizepart", partno_text, end_text, NULL};
        snprintf(partno_text, sizeof(partno_text), "%" PRIu64, partno);
        snprintf(end_text, sizeof(end_text), "%" PRIu64 "s", target_end);
        puts("Dry run only; no changes made. To apply, run this command as root:");
        printf("sudo %s --device %s --reserve-mib %" PRIu64 " --apply\n",
               argv[0], canonical_device, reserve_mib);
        fputs("Planned partition-table command: ", stdout);
        print_command("parted", parted_args);
        free(sys_path);
        free(canonical_device);
        close(disk_fd);
        return 0;
    }

    if (geteuid() != 0) {
        fprintf(stderr, "--apply requires root; rerun with sudo after reviewing the dry run\n");
        goto failure;
    }

    uuid[0] = '\0';
    type[0] = '\0';
    if (get_block_identity(canonical_device, uuid, sizeof(uuid), type, sizeof(type)) < 0 ||
        strcmp(uuid, TARGET_UUID) != 0 || strcmp(type, "ext4") != 0) {
        fprintf(stderr, "Refusing to apply: the target UUID or ext4 type changed after inspection\n");
        goto failure;
    }

    {
        char partno_text[32], end_text[64];
        char *parted_args[] = {"parted", "--script", disk_path, "unit", "s",
                               "resizepart", partno_text, end_text, NULL};
        snprintf(partno_text, sizeof(partno_text), "%" PRIu64, partno);
        snprintf(end_text, sizeof(end_text), "%" PRIu64 "s", target_end);
        puts("Expanding the existing partition only; no filesystem creation or formatting will be run.");
        if (run_command(parted_args) < 0) {
            fprintf(stderr, "Partition table was not confirmed updated; inspect it before retrying.\n");
            goto failure;
        }
    }

    {
        char *partprobe_args[] = {"partprobe", disk_path, NULL};
        if (run_command(partprobe_args) < 0) {
            fprintf(stderr,
                    "The on-disk partition table may now be expanded, but the kernel could not be told to reread it.\n"
                    "Do not format or shrink anything. Reboot, verify the partition, then rerun this tool.\n");
            goto failure;
        }
    }

    if (read_partition_geometry(sys_name, &sys_start, &sys_size, &partno) < 0)
        goto failure;
    target_bytes = (target_end - current_start + 1) * (uint64_t)sector_size;
    if (sys_start * SYSFS_SECTOR_BYTES != start_bytes ||
        sys_size * SYSFS_SECTOR_BYTES < target_bytes) {
        fprintf(stderr,
                "The kernel still reports the old partition size. The partition table may be updated,\n"
                "but the filesystem was not touched. Reboot, verify the partition, then rerun this tool.\n");
        goto failure;
    }

    {
        char *resize_args[] = {"resize2fs", canonical_device, NULL};
        if (run_command(resize_args) < 0) {
            fprintf(stderr,
                    "The partition has been expanded but resize2fs did not complete. The existing\n"
                    "filesystem was not reformatted; resolve the reported issue and rerun resize2fs.\n");
            goto failure;
        }
    }

    puts("Partition and ext4 filesystem expansion completed.");
    free(sys_path);
    free(canonical_device);
    close(disk_fd);
    return 0;

failure:
    if (disk_fd >= 0)
        close(disk_fd);
    free(sys_path);
    free(canonical_device);
    return 1;
}
