#!/bin/sh
# End-to-end tests for sys-fw-manager. Runs unprivileged. Everything happens
# under sys-fw-manager/.test-tmp; the real /urados, /data and sysfs are never
# touched. The kernel parameter is replaced by a regular file, which the tool
# writes and reads back exactly as it does for firmware_class.path.

set -u

HERE=$(cd "$(dirname "$0")/.." && pwd)
BIN=${SFM_BIN:-$HERE/build/sys-fw-manager}
T=$HERE/.test-tmp
FAILS=0
PASS=0

fail() { echo "FAIL: $*"; FAILS=$((FAILS + 1)); }
ok()   { PASS=$((PASS + 1)); }

check() { # check DESC COMMAND...
	desc=$1; shift
	if "$@"; then ok; else fail "$desc"; fi
}

rm -rf "$T"
mkdir -p "$T"

[ -x "$BIN" ] || { echo "missing binary: $BIN (run make first)"; exit 1; }

# Fixture trees.
#   A: high priority. B: low priority, shares a.bin and dir/x.bin with A.
A=$T/treeA
B=$T/treeB
mkdir -p "$A/brcm" "$A/dir" "$B/brcm" "$B/dir/deep" "$B/only-b"
printf 'A-a\n' > "$A/a.bin"
printf 'A-brcm\n' > "$A/brcm/chip.bin"
printf 'A-x\n' > "$A/dir/x.bin"
printf 'B-a\n' > "$B/a.bin"
printf 'B-b\n' > "$B/b.bin"
printf 'B-brcm-other\n' > "$B/brcm/other.bin"
printf 'B-x\n' > "$B/dir/x.bin"
printf 'B-deep\n' > "$B/dir/deep/d.bin"
printf 'B-only\n' > "$B/only-b/o.bin"
# Symlinks: a file link is merged; a dir link and a dangling link are skipped.
ln -s "$B/b.bin" "$B/link-b.bin"
ln -s "$B/only-b" "$B/dirlink"
ln -s "$T/nowhere" "$B/dangling.bin"

# Helper: write a config and return its path.
mkconf() { # mkconf NAME LINES...
	f=$T/$1.conf
	shift
	printf '%s\n' "$@" > "$f"
	echo "$f"
}

# --- Configuration parsing ---------------------------------------------------

# A missing config selects the default tree. Its existence on the host does
# not matter: only the message and the exit status are checked.
out=$("$BIN" -c "$T/does-not-exist.conf" -n 2>&1); rc=$?
case $out in *"not found; using /data/system/lib/firmware"*) ok ;; *) fail "missing config message: $out" ;; esac
if [ $rc -eq 0 ] || [ $rc -eq 1 ]; then ok; else fail "missing config exit status $rc"; fi

C=$(mkconf good "# comment" "" "  path = $A  " "path=$B/")
out=$("$BIN" -c "$C" -n 2>&1); rc=$?
check "valid config with two trees passes -n" [ $rc -eq 0 ]
case $out in
	*"2 search trees"*"1. $A"*"2. $B"*) ok ;;
	*) fail "-n order output wrong: $out" ;;
esac

C=$(mkconf single "path = $A")
"$BIN" -c "$C" -n >/dev/null 2>&1; rc=$?
check "single tree passes -n" [ $rc -eq 0 ]

for bad in \
	"path = relative/dir" \
	"path = /" \
	"path = $A/../x" \
	"path = $A/./x" \
	"path = " \
	"bogus = $A" \
	"no equals sign" \
	"path = $T/missing-dir" \
	; do
	C=$(mkconf bad "$bad")
	"$BIN" -c "$C" -n >/dev/null 2>&1; rc=$?
	if [ $rc -eq 0 ]; then fail "accepted bad config line: $bad"; else ok; fi
done

# A trailing slash is normalised, so the same directory listed twice is a
# duplicate and must be rejected.
C=$(mkconf dup "path = $A" "path = $A/")
"$BIN" -c "$C" -n >/dev/null 2>&1; rc=$?
check "trailing slash duplicate rejected" [ $rc -eq 2 ]

# A config with no entries must fail.
C=$(mkconf empty "# only comments")
"$BIN" -c "$C" -n >/dev/null 2>&1; rc=$?
check "empty config rejected" [ $rc -eq 2 ]

# Too many entries.
set -- ; i=0
C=$T/many.conf
: > "$C"
while [ $i -lt 17 ]; do echo "path = $A" >> "$C"; i=$((i + 1)); done
"$BIN" -c "$C" -n >/dev/null 2>&1; rc=$?
check "more than 16 entries rejected" [ $rc -eq 2 ]

# A path over the kernel's 255-byte limit.
long=/$(printf 'x%.0s' $(seq 1 260))
C=$(mkconf long "path = $long")
"$BIN" -c "$C" -n >/dev/null 2>&1; rc=$?
check "over-long path rejected" [ $rc -eq 2 ]

# Unknown option and extra argument.
"$BIN" -Z >/dev/null 2>&1; rc=$?
check "unknown option exits 2" [ $rc -eq 2 ]
"$BIN" extra >/dev/null 2>&1; rc=$?
check "extra argument exits 2" [ $rc -eq 2 ]
"$BIN" -V | grep -q '^sys-fw-manager ' ; check "-V prints version" [ $? -eq 0 ]

# --- Single tree: kernel gets the path verbatim ----------------------------

P=$T/param-single
C=$(mkconf s1 "path = $A")
rm -f "$P"; : > "$P"
"$BIN" -c "$C" -p "$P" -r "$T/run-s1" >/dev/null 2>&1; rc=$?
check "single tree run succeeds" [ $rc -eq 0 ]
check "single tree sets kernel path to the tree" \
	sh -c "[ \"\$(cat '$P')\" = '$A' ]"
check "single tree builds no merged generation" \
	sh -c "[ ! -e '$T/run-s1' ] || [ -z \"\$(ls -A '$T/run-s1')\" ]"

# --- Multiple trees: merged generation -------------------------------------

P=$T/param-multi
R=$T/run-multi
C=$(mkconf m1 "path = $A" "path = $B")
rm -f "$P"; : > "$P"
out=$("$BIN" -c "$C" -p "$P" -r "$R" 2>&1); rc=$?
check "multi tree run succeeds" [ $rc -eq 0 ]

GEN=$(cat "$P")
case $GEN in
	"$R"/gen-*) ok ;;
	*) fail "kernel path is not a generation dir: $GEN" ;;
esac
check "generation directory exists" [ -d "$GEN" ]

# Priority: A wins for shared names; B supplies the rest.
check "higher-priority file wins (a.bin)" sh -c "[ \"\$(cat '$GEN/a.bin')\" = 'A-a' ]"
check "higher-priority file wins (dir/x.bin)" sh -c "[ \"\$(cat '$GEN/dir/x.bin')\" = 'A-x' ]"
check "low-priority file fills gaps (b.bin)" sh -c "[ \"\$(cat '$GEN/b.bin')\" = 'B-b' ]"
check "nested dirs merged (brcm/chip.bin from A)" sh -c "[ \"\$(cat '$GEN/brcm/chip.bin')\" = 'A-brcm' ]"
check "nested dirs merged (brcm/other.bin from B)" sh -c "[ \"\$(cat '$GEN/brcm/other.bin')\" = 'B-brcm-other' ]"
check "deep nested file from B" sh -c "[ \"\$(cat '$GEN/dir/deep/d.bin')\" = 'B-deep' ]"
check "tree-only directory from B" sh -c "[ \"\$(cat '$GEN/only-b/o.bin')\" = 'B-only' ]"
check "file symlink in B is merged" sh -c "[ \"\$(cat '$GEN/link-b.bin')\" = 'B-b' ]"
check "dir symlink in B is not followed" [ ! -e "$GEN/dirlink" ]
check "dangling symlink in B is skipped" [ ! -e "$GEN/dangling.bin" ] && [ ! -L "$GEN/dangling.bin" ]
case $out in *"skipping $B/dirlink"*) ok ;; *) fail "no warning for dir symlink" ;; esac
case $out in *"skipping $B/dangling.bin"*) ok ;; *) fail "no warning for dangling symlink" ;; esac

# Links point into the source trees, so source edits are visible.
printf 'A-a-v2\n' > "$A/a.bin"
check "merged view reflects source edits" sh -c "[ \"\$(cat '$GEN/a.bin')\" = 'A-a-v2' ]"
printf 'A-a\n' > "$A/a.bin"

# --- Regeneration prunes old generations -----------------------------------

rm -f "$P"; : > "$P"
"$BIN" -c "$C" -p "$P" -r "$R" >/dev/null 2>&1
GEN2=$(cat "$P")
check "second run uses a new generation" [ "$GEN2" != "$GEN" ]
check "old generation pruned" [ ! -e "$GEN" ]
check "current generation kept" [ -d "$GEN2" ]
n=$(ls -1 "$R" | grep -c '^gen-')
check "exactly one generation remains" [ "$n" -eq 1 ]

# Changing the config to one tree removes the merged generation's use.
C1=$(mkconf m1s "path = $B")
rm -f "$P"; : > "$P"
"$BIN" -c "$C1" -p "$P" -r "$R" >/dev/null 2>&1
check "switching to one tree sets path to that tree" sh -c "[ \"\$(cat '$P')\" = '$B' ]"
n=$(ls -1 "$R" 2>/dev/null | grep -c '^gen-')
check "switching to one tree prunes all generations" [ "$n" -eq 0 ]

# --- Failure paths ---------------------------------------------------------

# Parameter file missing: exit 1 and no kernel change.
C=$(mkconf fail1 "path = $A")
"$BIN" -c "$C" -p "$T/no/such/param" -r "$T/run-fail" >/dev/null 2>&1; rc=$?
check "missing kernel parameter exits 1" [ $rc -eq 1 ]

# Read-back mismatch is reported (value differs from what was written).
# Simulate by pre-filling a longer value; a regular file keeps the tail.
P=$T/param-stale
printf 'this-is-a-much-longer-stale-value-that-stays-after-write' > "$P"
out=$("$BIN" -c "$C" -p "$P" -r "$T/run-fail" 2>&1); rc=$?
check "stale parameter tail is detected" [ $rc -eq 1 ]
case $out in *"reads back"*) ok ;; *) fail "no read-back message: $out" ;; esac

# Unwritable run directory.
mkdir -p "$T/ro"; chmod 0555 "$T/ro"
C=$(mkconf fail2 "path = $A" "path = $B")
"$BIN" -c "$C" -p "$T/param-x" -r "$T/ro/run" >/dev/null 2>&1; rc=$?
chmod 0755 "$T/ro"
if [ "$(id -u)" -eq 0 ]; then ok; else check "unwritable run directory exits 1" [ $rc -eq 1 ]; fi

# --- Summary ---------------------------------------------------------------

echo "sys-fw-manager tests: $PASS passed, $FAILS failed"
[ "$FAILS" -eq 0 ]
