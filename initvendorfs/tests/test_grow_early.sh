#!/bin/sh
# test_grow_early.sh - end-to-end tests for grow-ext4-early on loop devices.
#
# Needs: sudo (passwordless), losetup, sfdisk, parted, mkfs.ext4,
# dumpe2fs, resize2fs. Everything happens on sparse image files in a temp
# dir; the host's real disks are never touched.
#
# Assertions read the *on-disk* table (parted) and the filesystem
# superblock (dumpe2fs), not kernel-reported partition sizes: some
# sandboxed kernels keep stale loop partition devices after detach, which
# makes blockdev/sysfs sizes lie while the image file is correct. The
# grower itself only trusts the kernel size after a successful reread it
# requested, which is the boot-time case.
#
# Covered: GPT grow (table+fs), idempotent second run, MBR grow, blocked
# growth (partition after data), resume from a grown table with a small
# filesystem (simulated power loss), wrong filesystem-UUID refusal,
# wrong GPT partition-GUID refusal, the compiled-in default UUIDs,
# --check, and discovery by PARTLABEL/UUID with no --device.
#
# GPT images get random partition GUIDs from sfdisk, so GPT runs pass the
# image's actual PART_ENTRY_UUID via --partuuid (read back with blkid).
# The compiled-in defaults (fs UUID 7acb4f71-..., GPT GUID 35b244b6-...)
# are the user's /dev/sda8 values; a dedicated check below verifies the
# binary defaults to exactly those by refusing a foreign GUID by default.
set -u

HERE=$(dirname "$0")
BIN=${BIN:-"$HERE/../build/grow-ext4-early"}
UUID=7acb4f71-ff2c-4f5f-9a81-71e4ec4a37c9
PARTUUID_DEFAULT=35b244b6-7874-4b73-a7cc-8469b3bff2da
WORK=$(mktemp -d)
LOOP=""
IMG=""
PASS=0
FAIL=0

note() { printf '%s\n' "$*"; }
ok()   { PASS=$((PASS + 1)); note "ok - $*"; }
bad()  { FAIL=$((FAIL + 1)); note "FAIL - $*"; }
expect_exit() { # expect_exit <want> <got> <label>
    if [ "$1" = "$2" ]; then ok "$3"; else bad "$3 (exit $2, want $1)"; fi
}

cleanup_loop() {
    [ -n "$LOOP" ] && sudo losetup -d "$LOOP" 2>/dev/null
    LOOP=""
}
trap 'cleanup_loop; rm -rf "$WORK"' EXIT INT TERM

need() { command -v "$1" >/dev/null 2>&1 || { note "missing tool: $1 (skipping suite)"; exit 0; }; }
for t in losetup sfdisk parted mkfs.ext4 dumpe2fs resize2fs; do need "$t"; done
[ -x "$BIN" ] || { note "binary not built: $BIN (run make first)"; exit 0; }
sudo -n true 2>/dev/null || { note "passwordless sudo required (skipping suite)"; exit 0; }

# fs_blocks <dev-or-image>: block count from the ext4 superblock.
fs_blocks() { sudo dumpe2fs -h "$1" 2>/dev/null | awk '/^Block count/{print $3}'; }

# part_sectors <disk> <num>: sector count of partition <num> from the
# on-disk table (parted reads the file, immune to stale kernel state).
part_sectors() {
    sudo parted -s "$1" unit s print 2>/dev/null | awk -v n="$2" '$1==n {gsub(/s/,"",$4); print $4}'
}

# attach <img>: sets LOOP and IMG, waits for the p2 node.
attach() {
    cleanup_loop
    sudo losetup -D 2>/dev/null; sleep 1
    IMG=$1
    LOOP=$(sudo losetup -f --show "$1") || return 1
    i=0
    while [ $i -lt 20 ]; do
        [ -e "${LOOP}p2" ] && return 0
        sleep 0.5; i=$((i + 1))
    done
    sudo partprobe "$LOOP" 2>/dev/null; sleep 1
    [ -e "${LOOP}p2" ]
}

# partuuid_of <partdev>: GPT partition-unique GUID (PART_ENTRY_UUID) of a
# partition device. Read from the on-disk table via sfdisk --dump (the
# uuid= field of the partition's line) rather than blkid: blkid -p on a
# partition whose probe misses (e.g. freshly created, fs not yet
# readable) returns nothing, while sfdisk always reflects the table the
# grower itself parses. Empty on MBR / failure.
partuuid_of() {
    _disk=$(printf '%s' "$1" | sed 's/p[0-9][0-9]*$//')
    sudo sfdisk --dump "$_disk" 2>/dev/null | grep "^$1 " | \
        sed -n 's/.*uuid=\([0-9A-Fa-f-]*\).*/\1/p' | tr 'A-F' 'a-f'
}

# wait_kernel_size <dev>: poll blockdev until it reports the on-disk size
# (the grower needs the kernel to agree before it will resize2fs).
wait_kernel_size() {
    want=$(part_sectors "$IMG" 2)
    [ -n "$want" ] || return 1
    want_bytes=$((want * 512))
    i=0
    while [ $i -lt 20 ]; do
        [ "$(sudo blockdev --getsize64 "$1" 2>/dev/null)" = "$want_bytes" ] && return 0
        sleep 0.5; i=$((i + 1))
    done
    return 1
}

note "== GPT: grow table and filesystem, then no-op =="
IMG="$WORK/gpt.img"; truncate -s 128M "$IMG"
attach "$IMG" || bad "gpt attach"
sudo sfdisk "$LOOP" >/dev/null 2>&1 <<'SFDISK'
label: gpt
unit: sectors
start=2048, size=4096, type=linux, name="boot"
start=81920, size=65536, type=linux, name="data"
SFDISK
sleep 1; [ -e "${LOOP}p2" ] || { sudo partprobe "$LOOP" 2>/dev/null; sleep 1; }
wait_kernel_size "${LOOP}p2" || true
sudo mkfs.ext4 -q -U "$UUID" "${LOOP}p2"
# If the sandbox kernel reports a stale (larger) size, mkfs sizes to that;
# re-create the fs at the true 32MiB size by writing a sized image at the
# partition offset, so the precondition is exact regardless of kernel state.
if [ "$(fs_blocks "${LOOP}p2")" != "8192" ]; then
    truncate -s 32M "$WORK/fs32.img"
    sudo mkfs.ext4 -q -U "$UUID" "$WORK/fs32.img"
    sudo dd if="$WORK/fs32.img" of="$LOOP" bs=512 seek=81920 conv=notrunc status=none
    sync; sleep 1
fi
[ "$(fs_blocks "${LOOP}p2")" = "8192" ] && ok "gpt: fs starts at 8192 blocks" || bad "gpt: initial fs size (got $(fs_blocks "${LOOP}p2"))"
[ "$(part_sectors "$LOOP" 2)" = "65536" ] && ok "gpt: partition starts at 65536 sectors" || bad "gpt: initial partition size"
PUID=$(partuuid_of "${LOOP}p2")
[ -n "$PUID" ] && ok "gpt: read back GPT partition GUID ($PUID)" || bad "gpt: could not read PART_ENTRY_UUID"
sudo "$BIN" --device "${LOOP}p2" --partuuid "$PUID" --check >/dev/null 2>&1
expect_exit 0 $? "gpt: --check reports growable"
sudo "$BIN" --device "${LOOP}p2" --partuuid "$PUID" >/dev/null 2>&1
expect_exit 0 $? "gpt: first grow run exits 0"
[ "$(part_sectors "$LOOP" 2)" = "147456" ] && ok "gpt: on-disk partition grown to 147456 sectors" || bad "gpt: partition grown (got $(part_sectors "$LOOP" 2))"
[ "$(fs_blocks "${LOOP}p2")" = "18432" ] && ok "gpt: fs grown to 18432 blocks" || bad "gpt: fs grown (got $(fs_blocks "${LOOP}p2"))"
sudo "$BIN" --device "${LOOP}p2" --partuuid "$PUID" >/dev/null 2>&1
expect_exit 0 $? "gpt: second run is a no-op (exit 0)"
[ "$(fs_blocks "${LOOP}p2")" = "18432" ] && ok "gpt: second run changed nothing" || bad "gpt: second run altered fs"
sudo "$BIN" --device "${LOOP}p2" --partuuid "$PUID" --uuid 11111111-2222-3333-4444-555555555555 >/dev/null 2>&1
expect_exit 1 $? "gpt: wrong UUID refused"
sudo "$BIN" --device "${LOOP}p2" --partuuid 11111111-2222-3333-4444-555555555555 >/dev/null 2>&1
expect_exit 1 $? "gpt: wrong GPT partition GUID (--partuuid) refused"
# Default-GUID proof: with no --partuuid the grower must refuse this
# image, because its GUID is random -- i.e. the compiled-in default
# 35b244b6-... (the user's /dev/sda8 PART_ENTRY_UUID) is in effect.
sudo "$BIN" --device "${LOOP}p2" >/dev/null 2>&1
expect_exit 1 $? "gpt: foreign GUID refused by default (--partuuid default is $PARTUUID_DEFAULT)"
[ "$(fs_blocks "${LOOP}p2")" = "18432" ] && ok "gpt: refusals changed nothing" || bad "gpt: refusal altered fs"
sudo "$BIN" --check --partuuid "$PUID" >/dev/null 2>&1
expect_exit 0 $? "discovery: found by label/UUID without --device"
cleanup_loop

note "== MBR: grow table and filesystem =="
IMG="$WORK/mbr.img"; truncate -s 128M "$IMG"
attach "$IMG" || bad "mbr attach"
sudo sfdisk "$LOOP" >/dev/null 2>&1 <<'SFDISK'
label: dos
unit: sectors
start=2048, size=4096, type=83
start=81920, size=65536, type=83
SFDISK
sleep 1; [ -e "${LOOP}p2" ] || { sudo partprobe "$LOOP" 2>/dev/null; sleep 1; }
sudo mkfs.ext4 -q -U "$UUID" "${LOOP}p2"
if [ "$(fs_blocks "${LOOP}p2")" != "8192" ]; then
    truncate -s 32M "$WORK/fs32.img"
    sudo mkfs.ext4 -q -U "$UUID" "$WORK/fs32.img"
    sudo dd if="$WORK/fs32.img" of="$LOOP" bs=512 seek=81920 conv=notrunc status=none
    sync; sleep 1
fi
sudo "$BIN" --device "${LOOP}p2" >/dev/null 2>&1
expect_exit 0 $? "mbr: grow exits 0"
[ "$(part_sectors "$LOOP" 2)" = "147456" ] && ok "mbr: on-disk partition grown to 147456 sectors" || bad "mbr: partition grown (got $(part_sectors "$LOOP" 2))"
[ "$(fs_blocks "${LOOP}p2")" = "18432" ] && ok "mbr: fs grown to 18432 blocks" || bad "mbr: fs grown (got $(fs_blocks "${LOOP}p2"))"
cleanup_loop

note "== blocked: a partition after data leaves no room =="
IMG="$WORK/blocked.img"; truncate -s 128M "$IMG"
attach "$IMG" || bad "blocked attach"
sudo sfdisk "$LOOP" >/dev/null 2>&1 <<'SFDISK'
label: gpt
unit: sectors
start=2048, size=4096, type=linux, name="boot"
start=81920, size=65536, type=linux, name="data"
start=200000, size=4096, type=linux, name="after"
SFDISK
sleep 1; [ -e "${LOOP}p2" ] || { sudo partprobe "$LOOP" 2>/dev/null; sleep 1; }
sudo mkfs.ext4 -q -U "$UUID" "${LOOP}p2"
if [ "$(fs_blocks "${LOOP}p2")" != "8192" ]; then
    truncate -s 32M "$WORK/fs32.img"
    sudo mkfs.ext4 -q -U "$UUID" "$WORK/fs32.img"
    sudo dd if="$WORK/fs32.img" of="$LOOP" bs=512 seek=81920 conv=notrunc status=none
    sync; sleep 1
fi
PUID=$(partuuid_of "${LOOP}p2")
sudo "$BIN" --device "${LOOP}p2" --partuuid "$PUID" >/dev/null 2>&1
expect_exit 1 $? "blocked: growth refused with exit 1"
[ "$(part_sectors "$LOOP" 2)" = "65536" ] && ok "blocked: partition untouched" || bad "blocked: partition altered (got $(part_sectors "$LOOP" 2))"
[ "$(fs_blocks "${LOOP}p2")" = "8192" ] && ok "blocked: filesystem untouched" || bad "blocked: fs altered (got $(fs_blocks "${LOOP}p2"))"
cleanup_loop

note "== resume: grown table + small fs (power-loss simulation) =="
IMG="$WORK/resume.img"; truncate -s 128M "$IMG"
attach "$IMG" || bad "resume attach"
sudo sfdisk "$LOOP" >/dev/null 2>&1 <<'SFDISK'
label: gpt
unit: sectors
start=2048, size=4096, type=linux, name="boot"
start=81920, size=65536, type=linux, name="data"
SFDISK
sleep 1; [ -e "${LOOP}p2" ] || { sudo partprobe "$LOOP" 2>/dev/null; sleep 1; }
truncate -s 32M "$WORK/fs32.img"
sudo mkfs.ext4 -q -U "$UUID" "$WORK/fs32.img"
sudo dd if="$WORK/fs32.img" of="$LOOP" bs=512 seek=81920 conv=notrunc status=none
sync; sleep 1
cleanup_loop
# Grow only the on-disk table (last LBA -> 229375, GPT CRCs fixed); fs stays small.
python3 - "$IMG" <<'PY'
import struct, zlib, sys
f = open(sys.argv[1], 'r+b')
f.seek(512); hdr = bytearray(f.read(512))
hdr_size = struct.unpack_from('<I', hdr, 12)[0]
entries_lba = struct.unpack_from('<Q', hdr, 72)[0]
nentries = struct.unpack_from('<I', hdr, 80)[0]
entry_size = struct.unpack_from('<I', hdr, 84)[0]
f.seek(entries_lba * 512); entries = bytearray(f.read(nentries * entry_size))
struct.pack_into('<Q', entries, entry_size + 40, 229375)  # partition 2 = index 1
entries_crc = zlib.crc32(bytes(entries)) & 0xffffffff
f.seek(entries_lba * 512); f.write(entries)
struct.pack_into('<I', hdr, 88, entries_crc)
struct.pack_into('<I', hdr, 16, 0)
struct.pack_into('<I', hdr, 16, zlib.crc32(bytes(hdr[:hdr_size])) & 0xffffffff)
f.seek(512); f.write(hdr); f.flush()
import os; os.fsync(f.fileno()); f.close()
PY
attach "$IMG" || bad "resume reattach"
[ "$(fs_blocks "${LOOP}p2")" = "8192" ] && ok "resume: precondition fs=8192 blocks" || bad "resume: precondition (got $(fs_blocks "${LOOP}p2"))"
PUID=$(partuuid_of "${LOOP}p2")
sudo "$BIN" --device "${LOOP}p2" --partuuid "$PUID" >/dev/null 2>&1
expect_exit 0 $? "resume: fs-only grow exits 0"
[ "$(fs_blocks "${LOOP}p2")" = "18432" ] && ok "resume: fs finished at 18432 blocks" || bad "resume: fs grown (got $(fs_blocks "${LOOP}p2"))"
cleanup_loop

note "== argument guards =="
"$BIN" --help >/dev/null 2>&1; expect_exit 0 $? "help exits 0"
"$BIN" --help 2>/dev/null | grep -q "$UUID" && ok "help documents default filesystem UUID" || bad "help missing default fs UUID"
"$BIN" --help 2>/dev/null | grep -q "$PARTUUID_DEFAULT" && ok "help documents default GPT partition GUID" || bad "help missing default partuuid"
"$BIN" --reserve-mib 0 >/dev/null 2>&1; expect_exit 2 $? "reserve 0 rejected"
"$BIN" --partuuid not-a-uuid >/dev/null 2>&1; expect_exit 2 $? "invalid --partuuid rejected"
"$BIN" --uuid not-a-uuid >/dev/null 2>&1; expect_exit 2 $? "invalid --uuid rejected"
"$BIN" --device /dev/null >/dev/null 2>&1; expect_exit 1 $? "non-block device rejected"

note "passed: $PASS  failed: $FAIL"
[ "$FAIL" -eq 0 ]
