# initvendorfs

Early-boot code that lives on a **read-only vendor partition** instead of in
an initramfs in RAM — `initramfs` with `ram` replaced by `vendor`. PID 1
(uinit) itself comes from this partition, mounts it first, and runs these
steps before the real root's init units and before the data partition is
mounted. Because the partition is read-only and minimal, everything here is
self-contained: no shell scripts depending on a full userland, no `parted`,
no `blkid` binary at runtime.

The full design — layout, boot order, failure semantics, and what must ship
on the vendor partition — is in [`docs/INITVENDORFS.md`](../docs/INITVENDORFS.md).

## Components

| Path | Purpose |
| --- | --- |
| `src/grow-ext4-early.c` | Grows the data partition and its ext4 filesystem in place, at every boot, only when there is enough free space. Safe no-op when already grown; resumable after power loss. |
| `Makefile` | Builds `grow-ext4-early` (static with `STATIC=1`). |
| `tests/test_grow_early.sh` | Loop-device end-to-end tests (GPT, MBR, blocked, resume, guards, discovery). |
| `examples/root/` | Example vendor tree: the entry unit that grows first and mounts `/data` second. |

## Build

```sh
make -C initvendorfs            # dynamic binary
make -C initvendorfs STATIC=1   # fully static, for the smallest vendor image
make -C initvendorfs test       # loop-device tests (needs sudo + losetup/sfdisk/mkfs.ext4)
```

`grow-ext4-early` needs only a C11 compiler at build time. At runtime it
execs `resize2fs` by absolute path (`/sbin/resize2fs`, falling back to
`/usr/sbin/resize2fs`), so the vendor partition must ship e2fsprogs'
`resize2fs` (and its shared libraries, unless everything is static).

## Relationship to the former `tools/grow-ext4-partition`

Growth used to live in `tools/` as a manual, interactive utility (dry-run
by default, `--apply` as root, driven by `blkid`/`parted`/`partprobe`).
That code has moved here and been reworked for unattended boot. The
boot-time grower reuses its safety model — compiled-in data UUID,
compiled-in GPT partition GUID, ext4-only, grow-only, fixed partition
start, 16 MiB reserve — but replaces
the external tools with direct GPT/MBR and ext4-superblock parsing, drops
the dry-run/`--apply` split (a boot cannot review a prompt; use `--check`
for a preview), and adds the every-boot guarantees: detect free space,
no-op when grown, resume after an interrupted grow, and verify the result
instead of trusting exit codes.
