# initvendorfs: early boot from a read-only vendor partition

`initvendorfs` is Urados' early-boot environment. It plays the role of an
initramfs — the code that runs before the real root is mounted — with one
difference: it is **not unpacked into RAM**. It lives on a dedicated,
read-only partition called the *vendor partition* (`initvendorfs` is
"initramfs" with `ram` replaced by `vendor`), and the kernel boots PID 1
directly from it. Nothing is copied, decompressed, or thrown away; the
vendor filesystem simply stays mounted read-only for the life of the
system. Uinit already preserves `/vendor` across shutdown (see
[`docs/UINIT.md`](UINIT.md)), which is why the mountpoint below is `/vendor`.

This document describes the component for the first time: what is on the
partition, the order boot steps run in, and the contract each step must
keep. The first and currently only step is ext4 data-partition growth,
described at the end.

## Partition layout

A Urados device carries, in order:

| Partition | Contents | Mounted |
| --- | --- | --- |
| vendor (RO) | uinit (PID 1), `grow-ext4-early`, static `hw-init`, `modprobe`, trusted modules/firmware, the vendor entry unit | `/vendor`, read-only, for the whole boot |
| system (RO) | the real root filesystem (`/urados/...` units, binaries, libraries) | `/` (or the root uinit is pointed at) |
| data (RW) | `/data`: app homes, `/data/app_progs`, package state | `/data`, after growth |

Exact partition numbers and device names are image-specific; nothing in
initvendorfs depends on them. The grower finds the data partition by GPT
PARTLABEL (`data`) and then by filesystem UUID, never by a hardcoded
`/dev/sdXN` name, because enumeration order is not stable across boots,
docks, or USB re-enumeration.

## What ships on the vendor partition

The vendor partition is deliberately tiny and read-only, so it ships
binaries, not a userland:

- `uinit` — PID 1. Either dynamic (with its `libblkid` on the vendor tree)
  or static (`make uinit STATIC_LIB=blkid`); static is preferred here so
  early boot cannot fail on a missing library.
- `grow-ext4-early` — the growth step below. Static (`make -C initvendorfs
  STATIC=1`) is preferred for the same reason.
- `hw-init` — a statically linked hardware initializer. It sets the firmware
  class path, loads configured boot-critical modules, scans sysfs `modalias`
  entries, and invokes `/sbin/modprobe` for matching drivers. By default it
  prefers `/modules/$(uname -r)` and falls back to `/lib/modules/$(uname -r)`;
  the selected tree must match the running kernel.
- `/etc/hw-modules.conf` — required and optional early module policy installed
  with `hw-init`.
- `/modules/$(uname -r)` or `/lib/modules/$(uname -r)` — trusted,
  kernel-matched modules plus kmod metadata (`modules.dep`, `modules.alias`,
  and related files). BusyBox's compiled-in modules directory must match the
  selected location, or the location must be exposed through it.
- `/firmware` — trusted early firmware. Set
  `firmware_class.path=/firmware` on the kernel command line for built-in
  drivers that request firmware before userspace starts.
- `/sbin/modprobe` — a BusyBox or kmod-compatible executable available before
  the real root is mounted. `hw-init` is static, but it executes `modprobe`
  separately. For a non-`/` module root, `hw-init` chroots before invoking it,
  so the module root must contain the configured modprobe path.
- `resize2fs` — the one external program the grower execs, by absolute path
  (`/sbin/resize2fs`, falling back to `/usr/sbin/resize2fs`). Ship e2fsprogs'
  `resize2fs` with its shared libraries, or build the whole vendor tree
  static. There is no `parted`, `partprobe`, or `blkid` binary on the
  vendor partition: the grower parses GPT/MBR and the ext4 superblock
  itself, so it needs none of them.
- the vendor entry unit (`/urados/etc/urados/init/hw/init.uinit` on the
  vendor tree — see `initvendorfs/examples/root/`), plus whatever shell or
  `busybox` the units themselves invoke.

Everything on this partition is root-owned and read-only. Code here is
therefore part of the trusted boot chain: changing it means rebuilding the
vendor image, exactly like changing a bootloader or an initramfs.

## Boot order

PID 1 reads the vendor entry unit first. The order is strict, and the
example in `initvendorfs/examples/root/urados/etc/urados/init/hw/init.uinit`
shows it:

1. **Virtual filesystems.** `/proc`, `/sys`, `/dev` (devtmpfs). The hardware
   initializer needs `/sys` and `/dev`; the grower needs `/sys` to find disks
   and `/proc/mounts` to prove the data partition is not mounted yet.
2. **Hardware initialization.** `hw-init` configures `/firmware`, loads
   required vendor modules, and scans hardware aliases from `/sys/devices`,
   `/sys/bus`, `/sys/class`, `/sys/block`, `/sys/dev`, `/sys/firmware`, and
   `/sys/kernel` before root services start. It uses the running kernel
   release dynamically rather than a fixed module version. Missing namespaces
   are skipped, aliases are deduplicated, and sysfs symlinks are not followed.
   The invocation uses the portable `modprobe MODULE` form rather than
   kmod-only `-d` or `-S` options, so BusyBox modprobe is supported.
3. **Grow.** `grow-ext4-early` runs while the data partition is still
   unmounted — the only moment a partition table and filesystem can both
   be resized safely. It exits 0 when growth finished or there was nothing
   to do, and 1 when a step failed partway (see recovery below).
4. **Mount `/data`.** Only now is the data partition mounted, at its
   (possibly just enlarged) size, by the same UUID the grower guarded on.
5. **Handover.** The vendor unit `run`s the real root's entry unit
   (`/urados/etc/urados/init/hw/init.uinit` on the system partition; the
   staged example in `initvendorfs/examples/` runs a local stand-in,
   `units/handover.uinit`, so the tree validates without a second
   filesystem). Uinit stays PID 1; services, mounts, and shutdown units
   from then on are the root's own, exactly as in
   [`docs/UINIT.md`](UINIT.md).

Growth failures are **not** `optional`: the example uses plain `exec`, so a
failed grow stops the boot unit (PID 1 stays up, logs the failure, and
does not mount `/data`) rather than mounting a partition whose filesystem
may be smaller than its partition. A device that prefers to boot degraded
can mark the step `optional`, but then it must accept mounting the
un-grown filesystem until the next successful boot.

## Growing the data partition at every boot

`grow-ext4-early` (source: `initvendorfs/src/grow-ext4-early.c`) grows the
existing ext4 data partition toward the end of its disk and then grows the
filesystem to fill it. It runs on **every** boot, so its primary job is the
decision, not the resize:

- **Is there anything to do?** It computes the target end (disk size minus
  a 16 MiB reserve, `--reserve-mib`) and compares partition size and
  filesystem size (from the ext4 superblock) against it. If the partition
  already reaches the target and the filesystem already fills the
  partition, it changes nothing and exits 0. This is the normal case on
  every boot after the first.
- **Is there room?** Growth is allowed only when the data partition is the
  last partition on its disk and free space follows it. If another
  partition sits behind it, growth is refused (exit 1, nothing changed).
  The partition start never moves; the filesystem is never shrunk,
  formatted, or recreated.
- **Is this the right partition?** The filesystem UUID must match the
  compiled-in data UUID (`7acb4f71-ff2c-4f5f-9a81-71e4ec4a37c9` for current
  images; `--uuid` overrides for images built with a different one), the
  type must be ext4, and on GPT the PARTLABEL must be `data` and the
  partition-unique GUID (`PART_ENTRY_UUID`,
  `35b244b6-7874-4b73-a7cc-8469b3bff2da` for current images; `--partuuid`
  overrides). The two UUIDs are not interchangeable: the filesystem UUID
  identifies the filesystem being resized (and addresses the resize, see
  step 3 below), while the GPT GUID identifies the partition-table entry
  being grown. `resize2fs` uses the former and knows nothing of the
  latter. Any mismatch is a refusal, not a guess.
- **Is it safe to touch?** The partition must not be mounted. Early boot
  guarantees this by ordering (grow before mount); the grower also checks
  `/proc/mounts` and refuses if something mounted it first.

When growth is needed it proceeds in resumable steps, syncing after each
on-disk write:

1. Rewrite the one partition entry in place (GPT: primary entry, primary
   header CRC, then backup entries and backup header last; MBR: the single
   entry). CRCs are recomputed, never copied stale.
2. Ask the kernel to reread the table (`BLKRRPART`, falling back to a
   `BLKPG` rescan of the partition) and verify via sysfs that the new size
   is visible.
3. Run `resize2fs`, addressing the filesystem by UUID via
   `/dev/disk/by-uuid/<filesystem-uuid>` (falling back to the verified
   device path when no by-uuid node exists yet; `resize2fs` itself takes
   a device path and does not resolve a bare `UUID=...` argument), then
   **verify** by re-reading the superblock that the filesystem now fills
   the partition. Exit status alone is not trusted: `resize2fs` grows to
   the size the kernel reports, so a lagging reread would otherwise look
   like success while doing nothing.

Power loss between steps leaves a consistent, resumable state: a grown
table with a small filesystem is finished (filesystem step only) on the
next boot; a kernel that never reread the table is healed by that reboot.
Re-running the grower is always safe, which is what makes "every boot"
acceptable.

`--check` performs the read-only decision and prints what would happen,
for provisioning, support, and tests. Without `--device` the grower waits
up to `--timeout` seconds (default 30) for the data device to appear,
polling sysfs, because USB/MMC enumeration can lag PID 1.

### Relationship to the former manual utility

Growth used to live in `tools/grow-ext4-partition`, an interactive utility
(dry-run by default, explicit `--apply`, driven by `blkid`/`parted`/
`partprobe`). That code has moved here and been reworked for unattended
boot: it keeps the safety model — UUID guard, ext4-only, grow-only, fixed
start, 16 MiB reserve — but is self-contained (direct table/superblock
parsing, no `blkid`/`parted`/`partprobe`, absolute-path `resize2fs`) and
adds the every-boot contract above: no-op detection, resumability, and
result verification. [`docs/GROW-DATA-PARTITION.md`](GROW-DATA-PARTITION.md)
covers using the same grower by hand with `--check` previews.

## Failure semantics

| Situation | Grower exit | Boot effect (shipped example) |
| --- | --- | --- |
| Already grown / nothing to do | 0 | mounts `/data` normally |
| Grown successfully this boot | 0 | mounts `/data` at the new size |
| Data device not found within timeout | 0 (logged) | continues; the `/data` mount then reports the missing device |
| Another partition blocks growth | 1 | boot unit stops; `/data` is not mounted |
| Wrong UUID or GPT partition GUID / not ext4 / already mounted | 1 | boot unit stops; nothing was changed |
| Table grown, kernel reread failed | 1 | stops; next boot finishes the filesystem grow |
| `resize2fs` failed or did not fill | 1 | stops; next boot retries (never format) |

## Building and testing

```sh
make -C initvendorfs STATIC=1   # grower and static hw-init vendor binaries
make -C initvendorfs test       # loop-device tests: GPT/MBR grow, blocked,
                                # resume-after-interruption, guards, discovery
make -C init check-example      # the shipped root example still parses
init/build/uinit --root initvendorfs/examples/root --check -v
```

The loop-device tests use sparse image files only; they never touch a real
disk. A passing run proves the table rewriting, CRC handling, reread,
resize, verification, and every refusal path above on both GPT and MBR
images — but, as with all staged tests, validate on a disposable target
device before shipping a vendor image.

## Adding steps to initvendorfs

New early-boot steps belong here when they must run before the root is
mounted, must survive as trusted read-only code, or must not depend on the
root userland. Keep each step's contract identical to the grower's:
read-only-safe detection first, explicit no-op fast path, resumable
mutations with sync between steps, verification of the result, and exit
codes that let the unit choose between "stop the boot" and "boot degraded"
deliberately (`exec` vs `optional exec`). Document new steps in this file
and in `initvendorfs/README.md` when they land.
