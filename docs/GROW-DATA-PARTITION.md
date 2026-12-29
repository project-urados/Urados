# Growing the existing Urados data partition

Unattended, every-boot growth lives in
[`initvendorfs`](INITVENDORFS.md) (`grow-ext4-early`): it runs from the
read-only vendor partition before `/data` is mounted, detects whether there
is enough free space, grows only when needed, and resumes after an
interruption. This page covers using the same grower by hand on a running
system, where an operator wants a preview first.

`grow-ext4-early` expands the existing ext4 partition whose filesystem UUID
is `7acb4f71-ff2c-4f5f-9a81-71e4ec4a37c9` (PARTLABEL `data`, GPT
partition-unique GUID `35b244b6-7874-4b73-a7cc-8469b3bff2da`). Both UUIDs
are compiled in as guards (override with `--uuid` / `--partuuid` for
images built with different ones): the grower refuses a device with any
other filesystem UUID, any other GPT partition GUID, or a non-ext4
filesystem. The two are not interchangeable — the filesystem UUID is the
one `resize2fs` ends up targeting (addressed via
`/dev/disk/by-uuid/<uuid>`, with the device path as fallback), while the
GPT GUID (`PART_ENTRY_UUID`) only identifies the partition-table entry.
`--device` lets you provide the current device node if Linux assigned it
a different name; it does not relax the UUID checks. With no `--device`,
the grower finds the data partition by PARTLABEL, then by UUID.

The grower never formats, shrinks, moves, or changes the partition's
starting sector, and it refuses to grow a mounted filesystem. It changes
only the partition's end (when free space follows it on the disk), then
grows the ext4 filesystem to fill the enlarged partition and verifies the
result. It defaults to retaining 16 MiB at the end of the disk;
`--reserve-mib N` changes that reserve. If the partition already reaches
the target and the filesystem already fills it, it does nothing.

## Build and prerequisites

Build from the repository root:

```sh
make grow-data
# or, by component name:
make initvendorfs
```

The C program needs only a C11 compiler (no libraries beyond libc). At
runtime it parses GPT/MBR and the ext4 superblock directly — no `blkid`,
`parted`, or `partprobe` needed — and execs only e2fsprogs' `resize2fs` by
absolute path (`/sbin/resize2fs`, falling back to `/usr/sbin/resize2fs`).

## Preview, then grow

First inspect the decision. This is read-only and does not need root:

```sh
./initvendorfs/build/grow-ext4-early --check
```

If your device node differs, pass it explicitly:

```sh
./initvendorfs/build/grow-ext4-early --device /dev/sda8 --reserve-mib 16 --check
```

After verifying the device and the proposed target, grow it as root (the
partition must be unmounted; at boot, initvendorfs guarantees this by
running before the `/data` mount):

```sh
sudo ./initvendorfs/build/grow-ext4-early --device /dev/sda8 --reserve-mib 16
```

Keep the machine on reliable power and do not interrupt the operation. If
another partition follows the data partition, the grower refuses rather
than overlapping it. If a step cannot complete (for example the kernel
could not reread the table), it stops, leaves the on-disk state resumable,
and the next run — or the next boot — finishes only the remaining step.
Never format or shrink the partition to recover; diagnose the reported
error and rerun the grower.

This operation is designed to grow in place, but any partition-table edit
carries data-loss risk if the device or layout is misidentified. The UUID
check, `--check` preview, and fixed partition start reduce that risk; they
do not replace a backup or a review of the actual disk layout. For the
boot-time contract and failure table, see
[`docs/INITVENDORFS.md`](INITVENDORFS.md).
