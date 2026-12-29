# Growing the existing Urados data partition

`grow-ext4-partition` is a small C utility for expanding the existing ext4 partition whose filesystem UUID is `7acb4f71-ff2c-4f5f-9a81-71e4ec4a37c9` (the supplied `/dev/sda8`, PARTLABEL `data`). The UUID is compiled into the tool as a guard: it refuses a device with any other filesystem UUID or type. `--device` lets you provide the current device node if Linux assigned it a different name; it does not relax the UUID check.

The utility never formats, shrinks, moves, or changes the partition's starting sector. It changes only the partition's end, then asks `resize2fs` to grow the ext4 filesystem to the enlarged partition. It defaults to retaining 16 MiB at the end of the disk; `--reserve-mib N` changes that reserve. If the existing partition already reaches as far as the requested target, the program safely does nothing rather than shrinking it.

## Build and prerequisites

Build from the repository root:

```sh
make grow-data
```

The C program is compiled with the normal C toolchain. At runtime, the target Linux system needs `blkid`, GNU Parted (`parted`), `partprobe`, and e2fsprogs (`resize2fs`).

## Review, then apply

First inspect the detected disk, partition geometry, and proposed target. This is a read-only preview and does not need root:

```sh
./tools/build/grow-ext4-partition
```

If your device node differs, pass it explicitly:

```sh
./tools/build/grow-ext4-partition --device /dev/sda8 --reserve-mib 16
```

After verifying that the device is the intended disk and that the displayed target is appropriate, apply the change as root:

```sh
sudo ./tools/build/grow-ext4-partition --device /dev/sda8 --reserve-mib 16 --apply
```

Only use `--apply` after reviewing the dry run and ensuring you have a current backup. Keep the machine on reliable power and do not interrupt the operation. The tool does not check whether unrelated partitions occupy the proposed range; GNU Parted will reject an overlapping resize rather than overwrite another partition. If Parted reports an error (for example, because a GPT backup header or another partition needs separate attention), stop and inspect the partition table instead of forcing the operation.

## If a step cannot complete

The partition table is changed before `resize2fs` runs. If the kernel cannot reread the updated table, the utility stops before touching the filesystem and advises rebooting; after reboot, verify the layout and rerun the utility. If `resize2fs` itself fails, the partition may already be larger while the ext4 filesystem remains at its old size; do not format or shrink it. Diagnose the reported error, then run `sudo resize2fs /dev/sda8` (using the correct current device node) once the partition's larger size is visible to the kernel.

This operation is designed to grow in place, but any partition-table edit carries data-loss risk if the device or layout is misidentified. The UUID check, dry-run default, and fixed partition start reduce that risk; they do not replace a backup or a review of the actual disk layout.
