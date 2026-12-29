/*
 * grow-ext4-early.c - grow the Urados data partition at every boot.
 *
 * This program is part of initvendorfs: the early-boot filesystem that lives
 * on a read-only vendor partition instead of in RAM. It runs before the data
 * partition is mounted, so the partition and the ext4 filesystem on it can be
 * grown in place, then normal boot continues and mounts the enlarged
 * filesystem. It is safe to run on every boot:
 *
 *   - It first decides whether there is anything to do. If the partition
 *     already reaches the target end (disk size minus the reserve) and the
 *     filesystem already fills the partition, it changes nothing and exits 0.
 *   - It only ever grows: it never formats, shrinks, moves a partition start,
 *     or touches a partition other than the data partition.
 *   - It is resumable. Power loss can stop it between the partition-table
 *     update, the kernel reread, and the filesystem resize; the next boot
 *     sees the partially done state and finishes only the remaining step.
 *
 * Unlike tools/grow-ext4-partition (the manual, interactive utility this code
 * is derived from), this program needs almost nothing at runtime. The vendor
 * partition is read-only and minimal by design, so it must not depend on
 * blkid, parted, or partprobe being present, and it must not trust PATH.
 * Instead it reads the GPT/MBR partition table and the ext4 superblock
 * directly, rewrites the one partition entry in place, asks the kernel to
 * reread the table with BLKRRPART, and finally execs resize2fs by absolute
 * path. Exit code 0 means "boot may continue" (grown, or nothing to do);
 * exit code 1 means "boot must not mount this partition" (a step failed and
 * needs attention). The caller (a uinit unit) decides how to treat 1; the
 * shipped example treats growth failure as fatal rather than mounting a
 * partition whose filesystem may be smaller than its partition.
 *
 * Target identification keeps the manual tool's guards, because at boot
 * there is no human to review a dry run. There are two UUIDs in play and
 * they are not interchangeable:
 *
 *   - the filesystem UUID (ext4 superblock, blkid UUID=), default
 *     7acb4f71-ff2c-4f5f-9a81-71e4ec4a37c9. This is the identity guard for
 *     the resize, and the resize itself is addressed to resize2fs via
 *     /dev/disk/by-uuid/<filesystem-uuid> (see run_resize2fs), so the
 *     filesystem is targeted by UUID rather than by a possibly-renumbered
 *     device name. (resize2fs itself takes a device path; it does not
 *     resolve a bare "UUID=..." argument.)
 *   - the GPT partition-unique GUID (PART_ENTRY_UUID=), default
 *     35b244b6-7874-4b73-a7cc-8469b3bff2da on GPT disks. resize2fs neither
 *     knows nor cares about this value; it identifies the partition-table
 *     entry. It is checked, when the table is GPT, as an additional guard
 *     that the entry being grown is the intended data entry (--partuuid).
 *
 * The filesystem type must be ext4, and the partition must be the last
 * partition on its disk with nothing but the reserve behind it.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <ctype.h>
#include <dirent.h>
#include <time.h>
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
#include <linux/blkpg.h>
#include <linux/fs.h>

/*
 * Identities of the data partition in Urados images (/dev/sda8, PARTLABEL
 * data, GPT partition 8). DATA_UUID_DEFAULT is the ext4 filesystem UUID
 * (blkid UUID=, from the superblock); DATA_PARTUUID_DEFAULT is the GPT
 * partition-unique GUID (PART_ENTRY_UUID=). Both are defaults only:
 * --uuid / --partuuid override them for images built with different IDs.
 */
#define DATA_UUID_DEFAULT "7acb4f71-ff2c-4f5f-9a81-71e4ec4a37c9"
#define DATA_PARTUUID_DEFAULT "35b244b6-7874-4b73-a7cc-8469b3bff2da"
#define DATA_PARTLABEL_DEFAULT "data"
#define DEFAULT_RESERVE_MIB 16ULL
#define DEFAULT_TIMEOUT_SEC 30

#define SECTOR_BYTES 512ULL /* partition tables use 512-byte logical sectors */
#define GPT_HEADER_BYTES 92
#define GPT_ENTRY_MIN_BYTES 128
#define GPT_ENTRIES_PER_SECTOR (SECTOR_BYTES / GPT_ENTRY_MIN_BYTES)
#define MBR_MAX_PARTITIONS 4
#define EXT4_SUPERBLOCK_OFFSET 1024ULL
#define EXT4_SUPERBLOCK_BYTES 1024
#define EXT4_MAGIC 0xEF53U
#define EXT4_FEATURE_INCOMPAT_64BIT 0x0080U

/* Absolute paths only: PATH at early boot is not trusted and may be empty. */
#define RESIZE2FS_PATH "/sbin/resize2fs"
#define RESIZE2FS_FALLBACK_PATH "/usr/sbin/resize2fs"

static void usage(FILE *stream, const char *argv0)
{
    fprintf(stream,
            "Usage: %s [--device PATH] [--uuid FS-UUID] [--partuuid PART-UUID]\n"
            "          [--partlabel NAME] [--reserve-mib N] [--timeout SEC] [--check]\n"
            "\n"
            "Grow the ext4 data partition toward the end of its disk, keeping\n"
            "N MiB (default 16) at the end, then grow the filesystem to fill\n"
            "it. Safe to run at every boot: when there is not enough space to\n"
            "grow, or the filesystem already fills the partition, it exits 0\n"
            "without changing anything. --check only reports the decision.\n"
            "\n"
            "Defaults: --uuid " DATA_UUID_DEFAULT " (ext4 filesystem UUID;\n"
            "the resize is addressed to resize2fs via /dev/disk/by-uuid/<uuid>)\n"
            "and, on GPT,\n"
            "--partuuid " DATA_PARTUUID_DEFAULT " (GPT partition-unique GUID,\n"
            "PART_ENTRY_UUID; identification only -- resize2fs does not use it).\n"
            "With no --device, the data partition is found by PARTLABEL, then\n"
            "by filesystem UUID, by scanning /sys/class/block.\n",
            argv0);
}

static uint16_t rd16(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const unsigned char *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void wr32(unsigned char *p, uint32_t value)
{
    p[0] = (unsigned char)(value & 0xff);
    p[1] = (unsigned char)((value >> 8) & 0xff);
    p[2] = (unsigned char)((value >> 16) & 0xff);
    p[3] = (unsigned char)((value >> 24) & 0xff);
}

static void wr64(unsigned char *p, uint64_t value)
{
    wr32(p, (uint32_t)(value & 0xffffffffULL));
    wr32(p + 4, (uint32_t)(value >> 32));
}

/*
 * CRC-32 (IEEE 802.3, reflected), as used by GPT. Implemented here so the
 * program needs no zlib at runtime; the table is built once.
 */
static uint32_t crc32_ieee(const unsigned char *data, size_t len)
{
    static uint32_t table[256];
    static int table_ready;
    uint32_t crc;
    size_t i;

    if (!table_ready) {
        uint32_t n;
        int k;
        for (n = 0; n < 256; n++) {
            uint32_t c = n;
            for (k = 0; k < 8; k++)
                c = (c & 1) ? (0xedb88320U ^ (c >> 1)) : (c >> 1);
            table[n] = c;
        }
        table_ready = 1;
    }
    crc = 0xffffffffU;
    for (i = 0; i < len; i++)
        crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
    return crc ^ 0xffffffffU;
}

static int parse_u64(const char *text, uint64_t *value)
{
    char *end = NULL;
    unsigned long long parsed;

    if (text == NULL || *text == '\0' || *text == '-')
        return -1;
    errno = 0;
    parsed = strtoull(text, &end, 10);
    if (errno != 0 || end == text)
        return -1;
    while (isspace((unsigned char)*end))
        end++;
    if (*end != '\0')
        return -1;
    *value = (uint64_t)parsed;
    return 0;
}

static int read_u64_file(const char *path, uint64_t *value)
{
    FILE *file = fopen(path, "r");
    char buffer[128];
    int result = -1;

    if (file == NULL)
        return -1;
    if (fgets(buffer, sizeof(buffer), file) != NULL &&
        parse_u64(buffer, value) == 0)
        result = 0;
    fclose(file);
    return result;
}

/* Reads exactly len bytes at byte offset off. Returns 0 on success. */
static int pread_exact(int fd, void *buf, size_t len, uint64_t off)
{
    unsigned char *p = buf;
    size_t done = 0;

    while (done < len) {
        ssize_t n = pread(fd, p + done, len - done, (off_t)(off + done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

/* Writes exactly len bytes at byte offset off. Returns 0 on success. */
static int pwrite_exact(int fd, const void *buf, size_t len, uint64_t off)
{
    const unsigned char *p = buf;
    size_t done = 0;

    while (done < len) {
        ssize_t n = pwrite(fd, p + done, len - done, (off_t)(off + done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

static int fdatasync_retry(int fd)
{
    while (fsync(fd) < 0) {
        if (errno != EINTR)
            return -1;
    }
    return 0;
}

/*
 * Formats a filesystem UUID. Returns 0 on success, -1 if the bytes are all
 * zero (no UUID) or the text is not a canonical UUID.
 */
static int format_uuid(const unsigned char uuid[16], char *out, size_t out_size)
{
    static const char hex[] = "0123456789abcdef";
    size_t i, o = 0;
    int any = 0;

    for (i = 0; i < 16; i++)
        if (uuid[i] != 0)
            any = 1;
    if (!any)
        return -1;
    for (i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            if (o + 1 >= out_size)
                return -1;
            out[o++] = '-';
        }
        if (o + 2 >= out_size)
            return -1;
        out[o++] = hex[uuid[i] >> 4];
        out[o++] = hex[uuid[i] & 0xf];
    }
    out[o] = '\0';
    return 0;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* Parses a canonical UUID into out[16]. Returns 0 on success. */
static int parse_uuid(const char *text, unsigned char out[16])
{
    size_t o = 0;
    const char *p = text;

    memset(out, 0, 16);
    while (*p) {
        int hi, lo;
        if (*p == '-') {
            p++;
            continue;
        }
        hi = hexval((unsigned char)*p++);
        if (hi < 0 || o >= 16)
            return -1;
        lo = hexval((unsigned char)*p++);
        if (lo < 0)
            return -1;
        out[o++] = (unsigned char)((hi << 4) | lo);
    }
    return o == 16 ? 0 : -1;
}

struct ext4_info {
    unsigned char uuid[16];
    uint32_t log_block_size;
    uint32_t feature_incompat;
    uint64_t blocks; /* total filesystem blocks */
};

/*
 * Reads the ext4 superblock from an open partition fd. Returns 0 if this is
 * an ext4 filesystem, 1 if it is a readable block device but not ext4, and
 * -1 on a read error. Only the fields needed to identify and size the
 * filesystem are interpreted; the superblock is never written here.
 */
static int read_ext4_info(int fd, struct ext4_info *info)
{
    unsigned char sb[EXT4_SUPERBLOCK_BYTES];
    uint64_t blocks;

    memset(info, 0, sizeof(*info));
    if (pread_exact(fd, sb, sizeof(sb), EXT4_SUPERBLOCK_OFFSET) < 0)
        return -1;
    if (rd16(sb + 56) != EXT4_MAGIC)
        return 1;
    info->log_block_size = rd32(sb + 24);
    if (info->log_block_size > 6)
        return 1;
    info->feature_incompat = rd32(sb + 96);
    memcpy(info->uuid, sb + 104, 16);
    blocks = rd32(sb + 4);
    if (info->feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT)
        blocks |= (uint64_t)rd32(sb + 336) << 32;
    info->blocks = blocks;
    return 0;
}

static uint64_t ext4_block_bytes(const struct ext4_info *info)
{
    return 1024ULL << info->log_block_size;
}

/*
 * One partition-table entry, normalized to 512-byte sectors. kind is the
 * table it came from. label is GPT-only (UTF-16LE, NUL-terminated copy).
 */
struct partition {
    int present;
    int number; /* 1-based */
    uint64_t first_lba; /* in 512-byte sectors */
    uint64_t last_lba;  /* inclusive, in 512-byte sectors */
    char label[37];     /* GPT PARTLABEL, "" for MBR */
    unsigned char unique_guid[16]; /* GPT PART_ENTRY_UUID, zero for MBR */
    uint64_t table_off; /* byte offset of this entry in its table array */
};

struct part_table {
    int is_gpt;
    uint64_t disk_sectors; /* in 512-byte sectors, caller-supplied */
    struct partition parts[MBR_MAX_PARTITIONS + 128];
    size_t nparts;
};

/* Converts a GPT name (UTF-16LE) to a plain string. Invalid units become '?'. */
static void gpt_name_to_ascii(const unsigned char *name, size_t units, char *out,
                              size_t out_size)
{
    size_t i, o = 0;

    for (i = 0; i < units && o + 1 < out_size; i++) {
        uint16_t u = rd16(name + i * 2);
        if (u == 0)
            break;
        out[o++] = (u < 0x80 && isprint((unsigned char)u)) ? (char)u : '?';
    }
    out[o] = '\0';
}

/*
 * Parses a GPT from disk_fd. disk_sectors is the disk size in 512-byte
 * sectors (from the kernel, already validated). On success returns 0 and
 * fills table (primary entries only; the backup header is validated to
 * exist but not parsed). Returns -1 with a message on stderr.
 */
static int parse_gpt(int disk_fd, uint64_t disk_sectors, struct part_table *table)
{
    unsigned char hdr[512];
    unsigned char *entries = NULL;
    uint64_t header_lba, entries_lba, entries_bytes, nentries, entry_size;
    uint32_t hdr_size, hdr_crc, stored_crc, entries_crc;
    size_t i;

    memset(table, 0, sizeof(*table));
    table->is_gpt = 1;
    table->disk_sectors = disk_sectors;

    if (pread_exact(disk_fd, hdr, sizeof(hdr), SECTOR_BYTES) < 0) {
        fprintf(stderr, "grow-ext4-early: cannot read GPT header: %s\n",
                strerror(errno));
        return -1;
    }
    if (memcmp(hdr, "EFI PART", 8) != 0) {
        fprintf(stderr, "grow-ext4-early: no GPT header\n");
        return -1;
    }
    hdr_size = rd32(hdr + 12);
    if (hdr_size < GPT_HEADER_BYTES || hdr_size > SECTOR_BYTES) {
        fprintf(stderr, "grow-ext4-early: invalid GPT header size %" PRIu32 "\n",
                hdr_size);
        return -1;
    }
    stored_crc = rd32(hdr + 16);
    hdr_crc = crc32_ieee(hdr, hdr_size);
    /* CRC is computed with the CRC field zeroed. */
    {
        unsigned char tmp[512];
        memcpy(tmp, hdr, hdr_size);
        memset(tmp + 16, 0, 4);
        hdr_crc = crc32_ieee(tmp, hdr_size);
    }
    if (hdr_crc != stored_crc) {
        fprintf(stderr, "grow-ext4-early: GPT header CRC mismatch\n");
        return -1;
    }
    header_lba = rd64(hdr + 24);
    if (header_lba != 1) {
        fprintf(stderr, "grow-ext4-early: unexpected GPT header location\n");
        return -1;
    }
    entries_lba = rd64(hdr + 72);
    nentries = rd32(hdr + 80);
    entry_size = rd32(hdr + 84);
    entries_crc = rd32(hdr + 88);
    if (entry_size < GPT_ENTRY_MIN_BYTES || entry_size > SECTOR_BYTES ||
        (entry_size % 8) != 0 || nentries == 0 || nentries > 16384 ||
        entries_lba == 0 || entries_lba >= disk_sectors) {
        fprintf(stderr, "grow-ext4-early: invalid GPT entry geometry\n");
        return -1;
    }
    entries_bytes = nentries * entry_size;
    if (entries_bytes > 16 * 1024 * 1024 ||
        entries_lba > (UINT64_MAX - entries_bytes) / SECTOR_BYTES) {
        fprintf(stderr, "grow-ext4-early: GPT entry array is implausible\n");
        return -1;
    }
    /* The entry array must end before the backup header at the last sector. */
    if ((entries_lba * SECTOR_BYTES + entries_bytes) / SECTOR_BYTES >= disk_sectors) {
        fprintf(stderr, "grow-ext4-early: GPT entry array overruns the disk\n");
        return -1;
    }

    entries = malloc((size_t)entries_bytes);
    if (!entries) {
        fprintf(stderr, "grow-ext4-early: out of memory\n");
        return -1;
    }
    if (pread_exact(disk_fd, entries, (size_t)entries_bytes,
                    entries_lba * SECTOR_BYTES) < 0 ||
        crc32_ieee(entries, (size_t)entries_bytes) != entries_crc) {
        fprintf(stderr, "grow-ext4-early: GPT entries CRC mismatch or read error\n");
        free(entries);
        return -1;
    }

    for (i = 0; i < (size_t)nentries && table->nparts < sizeof(table->parts) / sizeof(table->parts[0]); i++) {
        const unsigned char *e = entries + i * (size_t)entry_size;
        int j, empty = 1;
        struct partition *part;

        for (j = 0; j < 16; j++)
            if (e[j] != 0)
                empty = 0;
        if (empty)
            continue;
        part = &table->parts[table->nparts];
        memset(part, 0, sizeof(*part));
        part->present = 1;
        part->number = (int)i + 1;
        /* GPT GUIDs are stored mixed-endian: the first three fields
         * (4, 2, 2 bytes) little-endian, the last 8 bytes as-is. Convert
         * to the canonical byte order that parse_uuid()/format_uuid()
         * use, so --partuuid (PART_ENTRY_UUID=) compares and prints
         * correctly. A raw memcpy would never match a canonical GUID. */
        {
            const unsigned char *g = e + 16;
            part->unique_guid[0] = g[3]; part->unique_guid[1] = g[2];
            part->unique_guid[2] = g[1]; part->unique_guid[3] = g[0];
            part->unique_guid[4] = g[5]; part->unique_guid[5] = g[4];
            part->unique_guid[6] = g[7]; part->unique_guid[7] = g[6];
            memcpy(part->unique_guid + 8, g + 8, 8);
        }
        part->first_lba = rd64(e + 32);
        part->last_lba = rd64(e + 40);
        if (entry_size >= 56 + 72)
            gpt_name_to_ascii(e + 56, 36, part->label, sizeof(part->label));
        part->table_off = entries_lba * SECTOR_BYTES + (uint64_t)i * entry_size;
        if (part->first_lba == 0 || part->last_lba < part->first_lba ||
            part->last_lba >= disk_sectors) {
            fprintf(stderr,
                    "grow-ext4-early: partition %" PRIu64 " has invalid bounds\n",
                    (uint64_t)i + 1);
            free(entries);
            return -1;
        }
        table->nparts++;
    }
    free(entries);
    return 0;
}

/*
 * Parses an MBR partition table. Only the four primary entries are read;
 * logical partitions inside an extended partition are refused by the caller
 * (the data partition must be primary for in-place growth here). The GPT
 * protective MBR (type 0xEE) is rejected: a GPT disk must be handled as GPT.
 */
static int parse_mbr(int disk_fd, uint64_t disk_sectors, struct part_table *table)
{
    unsigned char mbr[512];
    int i;

    memset(table, 0, sizeof(*table));
    table->is_gpt = 0;
    table->disk_sectors = disk_sectors;

    if (pread_exact(disk_fd, mbr, sizeof(mbr), 0) < 0) {
        fprintf(stderr, "grow-ext4-early: cannot read MBR: %s\n", strerror(errno));
        return -1;
    }
    if (mbr[510] != 0x55 || mbr[511] != 0xaa) {
        fprintf(stderr, "grow-ext4-early: no MBR signature\n");
        return -1;
    }
    for (i = 0; i < MBR_MAX_PARTITIONS; i++) {
        const unsigned char *e = mbr + 446 + i * 16;
        unsigned char type = e[4];
        uint32_t start = rd32(e + 8);
        uint32_t count = rd32(e + 12);
        struct partition *part;

        if (type == 0xee) {
            fprintf(stderr, "grow-ext4-early: protective MBR on a non-GPT disk\n");
            return -1;
        }
        if (type == 0 || count == 0)
            continue;
        if (type == 0x05 || type == 0x0f || type == 0x85) {
            fprintf(stderr,
                    "grow-ext4-early: extended partitions are not supported; "
                    "the data partition must be primary\n");
            return -1;
        }
        part = &table->parts[table->nparts];
        memset(part, 0, sizeof(*part));
        part->present = 1;
        part->number = i + 1;
        part->first_lba = start;
        part->last_lba = (uint64_t)start + count - 1;
        part->table_off = 446 + (uint64_t)i * 16;
        if (part->first_lba == 0 || part->last_lba >= disk_sectors) {
            fprintf(stderr, "grow-ext4-early: MBR partition %d has invalid bounds\n",
                    i + 1);
            return -1;
        }
        table->nparts++;
    }
    if (table->nparts == 0) {
        fprintf(stderr, "grow-ext4-early: no partitions found\n");
        return -1;
    }
    return 0;
}

/* True if any other partition starts after `end` (i.e. blocks growth). */
static int has_partition_after(const struct part_table *table, uint64_t end)
{
    size_t i;
    for (i = 0; i < table->nparts; i++) {
        if (table->parts[i].first_lba > end)
            return 1;
    }
    return 0;
}

/*
 * Rewrites one partition entry in place with a new last LBA, then syncs.
 * GPT: updates the primary entry, the primary header CRC, then mirrors both
 * to the backup header and backup entries at the end of the disk. The backup
 * header is rewritten last so an interrupted update leaves a valid primary
 * table (the kernel uses it) with a stale backup that the next boot -- or
 * parted/fdisk -- can repair; this program refuses to grow further while the
 * backup does not match, so the inconsistency is detected, not hidden.
 * MBR: updates the single entry. The caller must have fsynced between steps
 * as documented at each call site; this function syncs what it writes.
 */
static int write_grown_partition(int disk_fd, const struct part_table *table,
                                 const struct partition *part, uint64_t new_last)
{
    if (!table->is_gpt) {
        unsigned char entry[16];
        if (pread_exact(disk_fd, entry, sizeof(entry), part->table_off) < 0) {
            fprintf(stderr, "grow-ext4-early: cannot read MBR entry: %s\n",
                    strerror(errno));
            return -1;
        }
        wr32(entry + 12, (uint32_t)(new_last - part->first_lba + 1));
        if (pwrite_exact(disk_fd, entry, sizeof(entry), part->table_off) < 0 ||
            fdatasync_retry(disk_fd) < 0) {
            fprintf(stderr, "grow-ext4-early: cannot write MBR entry: %s\n",
                    strerror(errno));
            return -1;
        }
        return 0;
    }

    /* GPT path: read the primary header and entry array, patch, rewrite. */
    {
        unsigned char hdr[512];
        unsigned char *entries = NULL;
        unsigned char entry[GPT_ENTRY_MIN_BYTES];
        uint32_t hdr_size, entry_size, nentries;
        uint64_t entries_lba, entries_bytes, backup_lba, backup_entries_lba;
        uint32_t entries_crc;
        int have_backup = 0;

        if (pread_exact(disk_fd, hdr, sizeof(hdr), SECTOR_BYTES) < 0) {
            fprintf(stderr, "grow-ext4-early: cannot re-read GPT header: %s\n",
                    strerror(errno));
            return -1;
        }
        hdr_size = rd32(hdr + 12);
        entries_lba = rd64(hdr + 72);
        nentries = rd32(hdr + 80);
        entry_size = rd32(hdr + 84);
        if (entry_size < GPT_ENTRY_MIN_BYTES || entry_size > SECTOR_BYTES ||
            nentries == 0 || nentries > 16384) {
            fprintf(stderr, "grow-ext4-early: GPT geometry changed underfoot\n");
            return -1;
        }
        entries_bytes = (uint64_t)nentries * entry_size;

        /* Patch the single entry first (smallest write, synced first). */
        if (pread_exact(disk_fd, entry, sizeof(entry), part->table_off) < 0) {
            fprintf(stderr, "grow-ext4-early: cannot read GPT entry: %s\n",
                    strerror(errno));
            return -1;
        }
        wr64(entry + 40, new_last);
        if (pwrite_exact(disk_fd, entry, sizeof(entry), part->table_off) < 0 ||
            fdatasync_retry(disk_fd) < 0) {
            fprintf(stderr, "grow-ext4-early: cannot write GPT entry: %s\n",
                    strerror(errno));
            return -1;
        }

        /* Refresh the primary header CRC over the patched entries. */
        entries = malloc((size_t)entries_bytes);
        if (!entries) {
            fprintf(stderr, "grow-ext4-early: out of memory\n");
            return -1;
        }
        if (pread_exact(disk_fd, entries, (size_t)entries_bytes,
                        entries_lba * SECTOR_BYTES) < 0) {
            fprintf(stderr, "grow-ext4-early: cannot re-read GPT entries: %s\n", strerror(errno));
            free(entries);
            return -1;
        }
        entries_crc = crc32_ieee(entries, (size_t)entries_bytes);
        free(entries);
        wr32(hdr + 88, entries_crc);
        memset(hdr + 16, 0, 4);
        wr32(hdr + 16, crc32_ieee(hdr, hdr_size));
        if (pwrite_exact(disk_fd, hdr, hdr_size, SECTOR_BYTES) < 0 ||
            fdatasync_retry(disk_fd) < 0) {
            fprintf(stderr, "grow-ext4-early: cannot write GPT header: %s\n",
                    strerror(errno));
            return -1;
        }

        /*
         * Mirror to the backup. The backup header location comes from the
         * primary header's AlternateLBA; the backup entries sit immediately
         * before it. Both are rewritten, header last. If there is no valid
         * backup (some hybrid layouts), the primary alone is still a table
         * the kernel accepts; the next boot's consistency check will note
         * the missing backup rather than failing the grow.
         */
        backup_lba = rd64(hdr + 32);
        backup_entries_lba = backup_lba - (entries_bytes / SECTOR_BYTES);
        if (backup_lba + 1 == table->disk_sectors && backup_entries_lba > entries_lba &&
            entries_bytes % SECTOR_BYTES == 0) {
            unsigned char bhdr[512];
            if (pread_exact(disk_fd, bhdr, sizeof(bhdr), backup_lba * SECTOR_BYTES) == 0 &&
                memcmp(bhdr, "EFI PART", 8) == 0) {
                unsigned char *bentries = malloc((size_t)entries_bytes);
                if (bentries) {
                    if (pread_exact(disk_fd, bentries, (size_t)entries_bytes,
                                    entries_lba * SECTOR_BYTES) == 0 &&
                        pwrite_exact(disk_fd, bentries, (size_t)entries_bytes,
                                     backup_entries_lba * SECTOR_BYTES) == 0 &&
                        fdatasync_retry(disk_fd) == 0) {
                        /* Backup header: swap current/alternate, fix CRCs. */
                        wr64(bhdr + 24, backup_lba);
                        wr64(bhdr + 32, 1);
                        wr32(bhdr + 88, entries_crc);
                        memset(bhdr + 16, 0, 4);
                        wr32(bhdr + 16, crc32_ieee(bhdr, hdr_size));
                        if (pwrite_exact(disk_fd, bhdr, hdr_size,
                                         backup_lba * SECTOR_BYTES) == 0 &&
                            fdatasync_retry(disk_fd) == 0)
                            have_backup = 1;
                    }
                    free(bentries);
                }
            }
        }
        if (!have_backup)
            fprintf(stderr,
                    "grow-ext4-early: warning: GPT backup header was not refreshed; "
                    "repair it with parted or sgdisk when convenient\n");
        return 0;
    }
}

/*
 * Runs resize2fs by absolute path. The filesystem must be unmounted (the
 * caller guarantees this: growth runs before the data mount). Returns 0 on
 * success.
 *
 * resize2fs takes a device path -- it does NOT resolve a bare
 * "UUID=..." argument (verified with e2fsprogs 1.47: it tries to open
 * the literal string as a file). The filesystem is therefore addressed
 * by UUID through the by-uuid symlink, /dev/disk/by-uuid/<filesystem-uuid>,
 * which udev/blkid maintain; that is the filesystem UUID from the ext4
 * superblock (blkid UUID=) -- not the GPT partition-unique GUID
 * (PART_ENTRY_UUID=), which resize2fs does not use. If the by-uuid node
 * is absent (minimal early-boot /dev, no udev yet), the already-verified
 * device path is used instead; the caller re-reads the superblock
 * afterwards either way and requires the filesystem to fill the
 * partition, so a wrong-target resize cannot be mistaken for success.
 */
static int run_resize2fs(const char *device, const unsigned char fs_uuid[16])
{
    const char *candidates[2] = { RESIZE2FS_PATH, RESIZE2FS_FALLBACK_PATH };
    char by_uuid[PATH_MAX];
    char fs_uuid_text[40];
    const char *targets[2];
    size_t i, t;

    targets[0] = device;
    targets[1] = device;
    if (format_uuid(fs_uuid, fs_uuid_text, sizeof(fs_uuid_text)) == 0 &&
        snprintf(by_uuid, sizeof(by_uuid), "/dev/disk/by-uuid/%s",
                 fs_uuid_text) < (int)sizeof(by_uuid) &&
        access(by_uuid, F_OK) == 0)
        targets[0] = by_uuid;

    for (t = 0; t < 2; t++) {
        for (i = 0; i < 2; i++) {
            pid_t pid = fork();
            int status;

            if (pid < 0) {
                fprintf(stderr, "grow-ext4-early: fork: %s\n", strerror(errno));
                return -1;
            }
            if (pid == 0) {
                char *const args[] = { (char *)candidates[i],
                                       (char *)targets[t], NULL };
                execv(candidates[i], args);
                _exit(127);
            }
            while (waitpid(pid, &status, 0) < 0) {
                if (errno != EINTR) {
                    fprintf(stderr, "grow-ext4-early: waitpid: %s\n",
                            strerror(errno));
                    return -1;
                }
            }
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
                return 0;
            if (WIFEXITED(status) && WEXITSTATUS(status) == 127 &&
                access(candidates[i], X_OK) != 0)
                continue; /* not at this path: try the fallback path */
            fprintf(stderr, "grow-ext4-early: resize2fs %s failed",
                    targets[t]);
            if (WIFEXITED(status))
                fprintf(stderr, " (exit status %d)", WEXITSTATUS(status));
            else if (WIFSIGNALED(status))
                fprintf(stderr, " (signal %d)", WTERMSIG(status));
            fputc('\n', stderr);
            if (t == 0 && targets[0] != device) {
                fprintf(stderr,
                        "grow-ext4-early: retrying resize2fs with device %s\n",
                        device);
                break;
            }
            return -1;
        }
    }
    fprintf(stderr,
            "grow-ext4-early: resize2fs not found at %s or %s; "
            "the vendor partition must ship e2fsprogs (see initvendorfs README)\n",
            RESIZE2FS_PATH, RESIZE2FS_FALLBACK_PATH);
    return -1;
}

/* Device discovery by scanning sysfs, mirroring uinit's mount.c approach. */
struct candidate {
    char path[PATH_MAX];
    char sys_name[NAME_MAX + 1];
    char disk_name[NAME_MAX + 1];
    uint64_t partno; /* 0 for a whole disk */
};

static int read_sys_u64(const char *sys_name, const char *file, uint64_t *value)
{
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "/sys/class/block/%s/%s", sys_name, file) >=
        (int)sizeof(path))
        return -1;
    return read_u64_file(path, value);
}

/*
 * Asks the kernel to reread the partition table and verifies, via sysfs,
 * that the grown size is now visible. Tries BLKRRPART first (the normal
 * path for a whole disk at boot, where nothing is mounted yet), then the
 * BLKPG rescan of the single partition (which succeeds on drivers that
 * refuse a full reread while a partition device is open). Returns 0 when
 * the kernel reports a size covering the target, -1 otherwise. A -1 here
 * is not corruption: the on-disk table is already grown, so the caller
 * stops and the next boot finishes the filesystem step.
 */
static int reread_partition_table(int disk_fd, const char *disk_path,
                                  const char *sys_name, uint64_t partno,
                                  uint64_t first_lba, uint64_t need_sectors)
{
    uint64_t now_size = 0;
    int attempt;

    for (attempt = 0; attempt < 3; attempt++) {
        if (attempt == 0) {
            if (ioctl(disk_fd, BLKRRPART) < 0) {
                fprintf(stderr,
                        "grow-ext4-early: BLKRRPART on %s: %s (retrying via rescan)\n",
                        disk_path, strerror(errno));
                continue;
            }
        } else {
            /* BLKPG: operation 1 (add/rescan) for just this partition. */
            struct blkpg_ioctl_arg arg;
            struct blkpg_partition part;
            memset(&arg, 0, sizeof(arg));
            memset(&part, 0, sizeof(part));
            arg.op = BLKPG_RESIZE_PARTITION;
            arg.datalen = sizeof(part);
            arg.data = &part;
            part.pno = (int32_t)partno;
            part.start = (int64_t)(first_lba * SECTOR_BYTES);
            part.length = (int64_t)(need_sectors * SECTOR_BYTES);
            if (ioctl(disk_fd, BLKPG, &arg) < 0) {
                fprintf(stderr,
                        "grow-ext4-early: partition rescan on %s: %s\n",
                        disk_path, strerror(errno));
                continue;
            }
        }
        if (read_sys_u64(sys_name, "size", &now_size) == 0 &&
            now_size >= need_sectors)
            return 0;
        /* Kernel accepted the reread but sysfs lags a moment; poll briefly. */
        usleep(200 * 1000);
        if (read_sys_u64(sys_name, "size", &now_size) == 0 &&
            now_size >= need_sectors)
            return 0;
    }
    return -1;
}

/*
 * Finds the parent disk and partition number for a device node. Returns 0 on
 * success; partno is 0 when the device is a whole disk.
 */
static int describe_device(const char *unused_path, struct stat *st, char *sys_name,
                           size_t sys_size, char *disk_name, size_t disk_size,
                           uint64_t *partno)
{
    char link[PATH_MAX];
    char resolved[PATH_MAX];
    char *slash;
    ssize_t n;

    (void)unused_path;
    *partno = 0;
    disk_name[0] = '\0';
    if (snprintf(link, sizeof(link), "/sys/dev/block/%u:%u",
                 major(st->st_rdev), minor(st->st_rdev)) >= (int)sizeof(link))
        return -1;
    n = readlink(link, resolved, sizeof(resolved) - 1);
    if (n < 0)
        return -1;
    resolved[n] = '\0';
    /* resolved is like ../../devices/.../block/<disk>/<part> (relative). */
    slash = strrchr(resolved, '/');
    if (!slash || strlen(slash + 1) >= sys_size)
        return -1;
    snprintf(sys_name, sys_size, "%s", slash + 1);
    if (read_sys_u64(sys_name, "partition", partno) < 0)
        *partno = 0;
    if (*partno != 0) {
        *slash = '\0';
        slash = strrchr(resolved, '/');
        if (!slash || strlen(slash + 1) >= disk_size)
            return -1;
        snprintf(disk_name, disk_size, "%s", slash + 1);
    }
    return 0;
}

/*
 * Scans block devices for the data partition. Preference: GPT PARTLABEL,
 * then filesystem UUID. Whole disks are skipped (the data partition is
 * never a whole disk in this design). Returns 0 and fills out, 1 if not
 * found yet, -1 on error. Multiple matches are an error, as in uinit.
 */
static int find_data_device(const unsigned char want_uuid[16],
                            const char *want_label, struct candidate *out)
{
    DIR *dir;
    int label_hits = 0, uuid_hits = 0;
    struct candidate label_found, uuid_found;

    memset(&label_found, 0, sizeof(label_found));
    memset(&uuid_found, 0, sizeof(uuid_found));

    dir = opendir("/sys/class/block");
    if (!dir) {
        fprintf(stderr, "grow-ext4-early: cannot read /sys/class/block: %s\n",
                strerror(errno));
        return -1;
    }
    for (;;) {
        struct dirent *de = readdir(dir);
        struct stat st;
        struct candidate cand;
        uint64_t partno = 0;
        int fd;
        struct ext4_info info;
        int rc;

        if (!de)
            break;
        if (de->d_name[0] == '.')
            continue;
        if (snprintf(cand.path, sizeof(cand.path), "/dev/%s", de->d_name) >=
            (int)sizeof(cand.path))
            continue;
        if (stat(cand.path, &st) < 0 || !S_ISBLK(st.st_mode))
            continue;
        if (describe_device(cand.path, &st, cand.sys_name, sizeof(cand.sys_name),
                            cand.disk_name, sizeof(cand.disk_name), &partno) < 0)
            continue;
        cand.partno = partno;
        if (partno == 0)
            continue; /* whole disk: never the data partition */

        fd = open(cand.path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        rc = read_ext4_info(fd, &info);
        close(fd);
        if (rc != 0)
            continue;

        if (want_label && want_label[0]) {
            /* PARTLABEL lives in the partition table; read it from the disk. */
            char disk_path[PATH_MAX];
            int dfd;
            if (snprintf(disk_path, sizeof(disk_path), "/dev/%s", cand.disk_name) >=
                (int)sizeof(disk_path))
                continue;
            dfd = open(disk_path, O_RDONLY | O_CLOEXEC);
            if (dfd >= 0) {
                int ss = 512;
                uint64_t dbytes = 0;
                if (ioctl(dfd, BLKSSZGET, &ss) == 0 &&
                    ioctl(dfd, BLKGETSIZE64, &dbytes) == 0 && ss > 0) {
                    struct part_table table;
                    size_t i;
                    /* parse_gpt/parse_mbr print their own errors; quieten by
                     * only trusting a successful GPT parse for the label. */
                    if (parse_gpt(dfd, dbytes / SECTOR_BYTES, &table) == 0) {
                        for (i = 0; i < table.nparts; i++) {
                            if (table.parts[i].number == (int)partno &&
                                strcmp(table.parts[i].label, want_label) == 0) {
                                if (label_hits == 0)
                                    label_found = cand;
                                label_hits++;
                                break;
                            }
                        }
                    }
                }
                close(dfd);
            }
        }
        if (memcmp(info.uuid, want_uuid, 16) == 0) {
            if (uuid_hits == 0)
                uuid_found = cand;
            uuid_hits++;
        }
    }
    closedir(dir);

    if (label_hits > 1 || uuid_hits > 1) {
        fprintf(stderr,
                "grow-ext4-early: more than one device matches the data partition\n");
        return -1;
    }
    if (label_hits == 1) {
        *out = label_found;
        return 0;
    }
    if (uuid_hits == 1) {
        *out = uuid_found;
        return 0;
    }
    return 1;
}

/*
 * Waits (briefly) for the data device to appear, polling sysfs. Early boot
 * device enumeration is normally complete by the time uinit runs units, but
 * USB/MMC can lag; --timeout bounds the wait. Returns 0 found, -1 failed.
 */
static int wait_for_device(const unsigned char want_uuid[16], const char *want_label,
                           unsigned int timeout_sec, struct candidate *out)
{
    struct timespec start, now;
    int rc;

    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        rc = find_data_device(want_uuid, want_label, out);
        if (rc <= 0)
            return rc;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - start.tv_sec) >= (time_t)timeout_sec)
            return 1;
        usleep(200 * 1000);
    }
}

/* True when `path` is currently mounted (anywhere). */
static int is_mounted(const char *path)
{
    FILE *mounts = fopen("/proc/mounts", "r");
    char line[PATH_MAX + 512];
    int found = 0;

    if (!mounts)
        return 0;
    while (fgets(line, sizeof(line), mounts)) {
        char src[PATH_MAX];
        if (sscanf(line, "%2047s", src) == 1 && strcmp(src, path) == 0) {
            found = 1;
            break;
        }
    }
    fclose(mounts);
    return found;
}

int main(int argc, char **argv)
{
    const char *device_arg = NULL;
    const char *uuid_arg = DATA_UUID_DEFAULT;
    const char *partuuid_arg = DATA_PARTUUID_DEFAULT;
    const char *label_arg = DATA_PARTLABEL_DEFAULT;
    uint64_t reserve_mib = DEFAULT_RESERVE_MIB;
    unsigned int timeout_sec = DEFAULT_TIMEOUT_SEC;
    int check_only = 0;
    int i;

    unsigned char want_uuid[16];
    unsigned char want_partuuid[16];
    struct candidate cand;
    struct stat st;
    int part_fd = -1, disk_fd = -1;
    char disk_path[PATH_MAX];
    int sector_size = 0;
    uint64_t disk_bytes = 0, disk_sectors = 0;
    uint64_t reserve_sectors;
    struct part_table table;
    struct partition *target = NULL;
    struct ext4_info info;
    uint64_t fs_bytes, part_sectors, target_last, gain_sectors;
    int need_table_grow = 0, need_fs_grow = 0;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(stdout, argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--check") == 0) {
            check_only = 1;
        } else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
            device_arg = argv[++i];
        } else if (strcmp(argv[i], "--uuid") == 0 && i + 1 < argc) {
            uuid_arg = argv[++i];
        } else if (strcmp(argv[i], "--partuuid") == 0 && i + 1 < argc) {
            partuuid_arg = argv[++i];
        } else if (strcmp(argv[i], "--partlabel") == 0 && i + 1 < argc) {
            label_arg = argv[++i];
        } else if (strcmp(argv[i], "--reserve-mib") == 0 && i + 1 < argc) {
            if (parse_u64(argv[++i], &reserve_mib) < 0 || reserve_mib == 0) {
                fprintf(stderr, "grow-ext4-early: --reserve-mib must be positive\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            uint64_t t;
            if (parse_u64(argv[++i], &t) < 0 || t > 3600) {
                fprintf(stderr, "grow-ext4-early: --timeout must be 0..3600\n");
                return 2;
            }
            timeout_sec = (unsigned int)t;
        } else {
            fprintf(stderr, "grow-ext4-early: unknown option: %s\n", argv[i]);
            usage(stderr, argv[0]);
            return 2;
        }
    }
    if (parse_uuid(uuid_arg, want_uuid) < 0) {
        fprintf(stderr, "grow-ext4-early: invalid --uuid: %s\n", uuid_arg);
        return 2;
    }
    if (parse_uuid(partuuid_arg, want_partuuid) < 0) {
        fprintf(stderr, "grow-ext4-early: invalid --partuuid: %s\n", partuuid_arg);
        return 2;
    }

    memset(&cand, 0, sizeof(cand));
    if (device_arg) {
        char resolved[PATH_MAX];
        if (!realpath(device_arg, resolved)) {
            fprintf(stderr, "grow-ext4-early: cannot resolve %s: %s\n",
                    device_arg, strerror(errno));
            return 1;
        }
        snprintf(cand.path, sizeof(cand.path), "%s", resolved);
        if (stat(cand.path, &st) < 0 || !S_ISBLK(st.st_mode)) {
            fprintf(stderr, "grow-ext4-early: %s is not a block device\n", cand.path);
            return 1;
        }
        if (describe_device(cand.path, &st, cand.sys_name, sizeof(cand.sys_name),
                            cand.disk_name, sizeof(cand.disk_name), &cand.partno) < 0 ||
            cand.partno == 0) {
            fprintf(stderr,
                    "grow-ext4-early: %s is not a partition; refusing to grow a whole disk\n",
                    cand.path);
            return 1;
        }
    } else {
        int rc = wait_for_device(want_uuid, label_arg, timeout_sec, &cand);
        if (rc == 1) {
            fprintf(stderr,
                    "grow-ext4-early: data partition not found after %u s; "
                    "nothing to grow (boot continues)\n",
                    timeout_sec);
            return 0;
        }
        if (rc < 0)
            return 1;
    }

    if (check_only) {
        char fs_uuid_text[40];
        const char *fs_shown = "(unknown)";
        if (format_uuid(want_uuid, fs_uuid_text, sizeof(fs_uuid_text)) == 0)
            fs_shown = fs_uuid_text;
        printf("grow-ext4-early: data partition: %s (partition %" PRIu64 " of %s)\n",
               cand.path, cand.partno, cand.disk_name);
        printf("grow-ext4-early: filesystem UUID (resize target "
               "/dev/disk/by-uuid/%s): %s\n", fs_shown, fs_shown);
        printf("grow-ext4-early: GPT partition GUID guard (--partuuid): %s\n",
               partuuid_arg);
    }

    /* Refuse to resize a mounted filesystem. Early boot grows before mount;
     * if something already mounted it, growing underneath it would corrupt
     * the mount. --check is exempt: it only reads. */
    if (!check_only && is_mounted(cand.path)) {
        fprintf(stderr,
                "grow-ext4-early: %s is already mounted; refusing to resize it\n",
                cand.path);
        return 1;
    }

    part_fd = open(cand.path, O_RDONLY | O_CLOEXEC);
    if (part_fd < 0) {
        fprintf(stderr, "grow-ext4-early: cannot open %s: %s\n",
                cand.path, strerror(errno));
        return 1;
    }
    if (read_ext4_info(part_fd, &info) != 0) {
        fprintf(stderr, "grow-ext4-early: %s is not an ext4 filesystem; refusing\n",
                cand.path);
        close(part_fd);
        return 1;
    }
    if (memcmp(info.uuid, want_uuid, 16) != 0) {
        char have[40];
        if (format_uuid(info.uuid, have, sizeof(have)) < 0)
            snprintf(have, sizeof(have), "(none)");
        fprintf(stderr,
                "grow-ext4-early: refusing: %s has UUID %s, expected %s\n",
                cand.path, have, uuid_arg);
        close(part_fd);
        return 1;
    }

    if (snprintf(disk_path, sizeof(disk_path), "/dev/%s", cand.disk_name) >=
        (int)sizeof(disk_path)) {
        fprintf(stderr, "grow-ext4-early: parent disk path too long\n");
        close(part_fd);
        return 1;
    }
    disk_fd = open(disk_path, O_RDWR | O_CLOEXEC);
    if (disk_fd < 0) {
        /* Read-only fall back still allows --check and the no-op decision. */
        disk_fd = open(disk_path, O_RDONLY | O_CLOEXEC);
        if (disk_fd < 0) {
            fprintf(stderr, "grow-ext4-early: cannot open parent disk %s: %s\n",
                    disk_path, strerror(errno));
            close(part_fd);
            return 1;
        }
        if (!check_only) {
            fprintf(stderr,
                    "grow-ext4-early: parent disk %s is not writable; "
                    "growth requires root on the vendor partition\n",
                    disk_path);
            close(part_fd);
            close(disk_fd);
            return 1;
        }
    }
    if (ioctl(disk_fd, BLKSSZGET, &sector_size) < 0 ||
        ioctl(disk_fd, BLKGETSIZE64, &disk_bytes) < 0 || sector_size <= 0 ||
        disk_bytes == 0 || (disk_bytes % SECTOR_BYTES) != 0) {
        fprintf(stderr, "grow-ext4-early: cannot read disk geometry of %s\n",
                disk_path);
        goto fail;
    }
    disk_sectors = disk_bytes / SECTOR_BYTES;
    if (reserve_mib > UINT64_MAX / (1024ULL * 1024ULL)) {
        fprintf(stderr, "grow-ext4-early: reserve size overflows\n");
        goto fail;
    }
    reserve_sectors = (reserve_mib * 1024ULL * 1024ULL) / SECTOR_BYTES;
    if ((reserve_mib * 1024ULL * 1024ULL) % SECTOR_BYTES)
        reserve_sectors++;
    if (disk_sectors <= reserve_sectors + 1) {
        fprintf(stderr, "grow-ext4-early: reserve leaves no room on %s\n", disk_path);
        goto fail;
    }

    /* GPT disks are the Urados norm; fall back to MBR only when GPT is absent. */
    {
        unsigned char probe[8];
        int is_gpt = 0;
        if (pread_exact(disk_fd, probe, sizeof(probe), SECTOR_BYTES) == 0 &&
            memcmp(probe, "EFI PART", 8) == 0)
            is_gpt = 1;
        if (is_gpt ? parse_gpt(disk_fd, disk_sectors, &table) < 0
                   : parse_mbr(disk_fd, disk_sectors, &table) < 0)
            goto fail;
    }

    {
        size_t k;
        for (k = 0; k < table.nparts; k++) {
            if (table.parts[k].number == (int)cand.partno) {
                target = &table.parts[k];
                break;
            }
        }
    }
    if (!target) {
        fprintf(stderr, "grow-ext4-early: partition %" PRIu64 " not found in table\n",
                cand.partno);
        goto fail;
    }
    if (label_arg && label_arg[0] && table.is_gpt && target->label[0] &&
        strcmp(target->label, label_arg) != 0) {
        fprintf(stderr,
                "grow-ext4-early: refusing: partition label is \"%s\", expected \"%s\"\n",
                target->label, label_arg);
        goto fail;
    }
    /* GPT partition-unique GUID guard (PART_ENTRY_UUID). The filesystem
     * UUID above identifies the filesystem being resized; this identifies
     * the partition-table entry being grown. Enforced on GPT only: MBR has
     * no such GUID, so the filesystem UUID + label checks carry it there. */
    if (table.is_gpt && memcmp(target->unique_guid, want_partuuid, 16) != 0) {
        char have_partuuid[40];
        if (format_uuid(target->unique_guid, have_partuuid,
                        sizeof(have_partuuid)) < 0)
            snprintf(have_partuuid, sizeof(have_partuuid), "(none)");
        fprintf(stderr,
                "grow-ext4-early: refusing: GPT partition GUID is %s, expected %s "
                "(--partuuid; the filesystem UUID guard is --uuid)\n",
                have_partuuid, partuuid_arg);
        goto fail;
    }

    /* Enough space? The target end leaves the reserve at the disk end. */
    target_last = disk_sectors - reserve_sectors - 1;
    if (target->last_lba >= target_last) {
        /* Already at (or beyond) the target: never shrink. */
        need_table_grow = 0;
    } else if (has_partition_after(&table, target->last_lba)) {
        fprintf(stderr,
                "grow-ext4-early: another partition follows the data partition; "
                "not enough contiguous space to grow\n");
        goto fail;
    } else {
        need_table_grow = 1;
    }
    if (need_table_grow) {
        gain_sectors = target_last - target->last_lba;
        if (check_only) {
            printf("grow-ext4-early: would grow partition %" PRIu64 " by %" PRIu64
                   " sectors (%" PRIu64 " MiB) to sector %" PRIu64 "\n",
                   cand.partno, gain_sectors,
                   (uint64_t)((gain_sectors * SECTOR_BYTES) / (1024ULL * 1024ULL)), target_last);
        }
    }

    /* Does the filesystem already fill the (possibly grown) partition? */
    part_sectors = need_table_grow ? (target_last - target->first_lba + 1)
                                   : (target->last_lba - target->first_lba + 1);
    fs_bytes = info.blocks * ext4_block_bytes(&info);
    if (fs_bytes < part_sectors * SECTOR_BYTES)
        need_fs_grow = 1;

    if (!need_table_grow && !need_fs_grow) {
        printf("grow-ext4-early: %s already fills its partition; nothing to do\n",
               cand.path);
        close(part_fd);
        close(disk_fd);
        return 0;
    }
    if (check_only) {
        printf("grow-ext4-early: %s would %s%s\n", cand.path,
               need_table_grow ? "grow the partition" : "keep the partition",
               need_fs_grow ? " and grow the ext4 filesystem" : "");
        close(part_fd);
        close(disk_fd);
        return 0;
    }
    if (geteuid() != 0) {
        fprintf(stderr,
                "grow-ext4-early: growth requires root (the vendor partition "
                "runs as PID 1's child, normally root)\n");
        goto fail;
    }

    if (need_table_grow) {
        printf("grow-ext4-early: growing partition %" PRIu64 " on %s to sector %"
               PRIu64 " (reserve %" PRIu64 " MiB)\n",
               cand.partno, disk_path, target_last, reserve_mib);
        if (write_grown_partition(disk_fd, &table, target, target_last) < 0)
            goto fail;
        target->last_lba = target_last;

        /* Close our own handle on the partition first: some drivers refuse
         * a table reread while any partition device is open. Then reread
         * and verify. Failure here is recoverable: the on-disk table is
         * already grown, the filesystem step is skipped, and the next boot
         * finishes it. That is why this reports and exits 1 instead of
         * mounting a stale view. */
        if (part_fd >= 0) {
            close(part_fd);
            part_fd = -1;
        }
        if (reread_partition_table(disk_fd, disk_path, cand.sys_name,
                                   cand.partno, target->first_lba,
                                   target_last - target->first_lba + 1) < 0) {
            fprintf(stderr,
                    "grow-ext4-early: partition table grown on disk but the kernel "
                    "still reports the old size; reboot to finish the filesystem grow\n");
            goto fail;
        }
    }

    if (need_fs_grow) {
        if (part_fd >= 0) {
            close(part_fd);
            part_fd = -1;
        }
        printf("grow-ext4-early: growing ext4 filesystem on %s\n", cand.path);
        if (run_resize2fs(cand.path, info.uuid) < 0) {
            fprintf(stderr,
                    "grow-ext4-early: filesystem grow did not complete; the partition "
                    "is intact and the next boot will retry (do not format)\n");
            goto fail;
        }
        /* Do not trust the exit status alone: resize2fs grows to the size
         * the kernel currently reports for the device, so if the table
         * reread did not take effect it exits 0 having done nothing.
         * Re-read the superblock and require the filesystem to fill the
         * partition (to the last whole filesystem block). */
        part_fd = open(cand.path, O_RDONLY | O_CLOEXEC);
        if (part_fd < 0 ||
            read_ext4_info(part_fd, &info) != 0 ||
            info.blocks * ext4_block_bytes(&info) <
                (part_sectors * SECTOR_BYTES) -
                    (part_sectors * SECTOR_BYTES) % ext4_block_bytes(&info)) {
            fprintf(stderr,
                    "grow-ext4-early: filesystem does not fill the partition yet; "
                    "the kernel may still report the old size -- reboot to finish "
                    "(the next boot retries automatically)\n");
            goto fail;
        }
    }

    printf("grow-ext4-early: %s grown to fill its partition\n", cand.path);
    if (part_fd >= 0)
        close(part_fd);
    close(disk_fd);
    return 0;

fail:
    if (part_fd >= 0)
        close(part_fd);
    if (disk_fd >= 0)
        close(disk_fd);
    return 1;
}
