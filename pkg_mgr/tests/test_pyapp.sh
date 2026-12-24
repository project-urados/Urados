#!/bin/sh
# End-to-end test for PyApp packages: a .pyz manifest entry run by the device
# Python 3 interpreter.
#
# pyappc builds a real signed package from the SQLite3/ctypes example. urpkg
# installs it and starts it. The staged root has no Python runtime, so the
# device interpreter there is pyfake, a static stand-in that reports the exact
# command line, identity, flags and environment urpkg gives it. The real
# .pyz is also executed with the host python3, so the bundled code runs.
#
# install and start need root. They run through passwordless sudo against
# pkg_mgr/build/test-pyapp/root, so no real account or /data path is touched.
set -eu

HERE=$(cd "$(dirname "$0")/.." && pwd)
REPO=$(cd "$HERE/.." && pwd)
B="$HERE/build"
T="$B/test-pyapp"
ROOT="$T/root"
URPKG="$B/urpkg"
URDEV="$B/urdev"
PYAPPC="$REPO/pyapp/build/pyappc"
EXAMPLE="$REPO/pyapp/examples/sqlite-ctypes"
PASS=0
FAIL=0

ok()  { PASS=$((PASS + 1)); echo "  ok    $1"; }
bad() { FAIL=$((FAIL + 1)); echo "  FAIL  $1"; }

# expect_ok DESC CMD...: the command must succeed.
expect_ok() {
    desc=$1; shift
    if "$@" >"$T/last.log" 2>&1; then ok "$desc"; else bad "$desc"; sed 's/^/          /' "$T/last.log"; fi
}
# expect_fail DESC CMD...: the command must fail.
expect_fail() {
    desc=$1; shift
    if "$@" >"$T/last.log" 2>&1; then bad "$desc (it succeeded)"; sed 's/^/          /' "$T/last.log"; else ok "$desc"; fi
}
# expect_eq DESC WANT GOT
expect_eq() {
    if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 (want '$2', got '$3')"; fi
}
# expect_grep DESC PATTERN FILE: FILE must contain a line matching PATTERN.
expect_grep() {
    if grep -q -- "$2" "$3"; then ok "$1"; else bad "$1 (no line matching '$2')"; sed 's/^/          /' "$3"; fi
}

echo "== build"
make -C "$HERE" all >/dev/null
make -C "$REPO/pyapp" all >/dev/null
sudo -n true

echo "== prepare"
sudo -n rm -rf "$T"
mkdir -p "$T"
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$T/root.key" -out "$T/root.crt" \
    -days 3650 -subj "/CN=Urados PyApp Test Root" \
    -addext "basicConstraints=critical,CA:TRUE" \
    -addext "keyUsage=critical,keyCertSign,cRLSign" >/dev/null 2>&1
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$T/company.key" >/dev/null 2>&1
"$URDEV" csr "$T/company.key" "$T/company.csr" "PyApp Test Publisher" >/dev/null
cat > "$T/codesign.ext" <<'EOF'
basicConstraints=critical,CA:FALSE
keyUsage=critical,digitalSignature
extendedKeyUsage=codeSigning
subjectKeyIdentifier=hash
authorityKeyIdentifier=keyid,issuer
EOF
openssl x509 -req -in "$T/company.csr" -CA "$T/root.crt" -CAkey "$T/root.key" \
    -CAcreateserial -out "$T/company.crt" -days 365 -sha256 \
    -extfile "$T/codesign.ext" >/dev/null 2>&1
cp "$T/company.crt" "$T/company-chain.pem"

sudo -n mkdir -p "$ROOT/etc/urados/keys" "$ROOT/data"
sudo -n cp /etc/login.defs "$ROOT/etc/login.defs"
printf 'root:x:0:0:root:/root:/bin/sh\n' | sudo -n tee "$ROOT/etc/passwd" >/dev/null
printf 'root:x:0:\nusers:x:100:\n' | sudo -n tee "$ROOT/etc/group" >/dev/null
printf 'root:!:19000:0:99999:7:::\n' | sudo -n tee "$ROOT/etc/shadow" >/dev/null
printf 'root:!::\nusers:!::\n' | sudo -n tee "$ROOT/etc/gshadow" >/dev/null
sudo -n chmod 600 "$ROOT/etc/shadow" "$ROOT/etc/gshadow"
USERS_GID=$(awk -F: '$1=="users"{print $3}' "$ROOT/etc/group")
sudo -n chown "0:$USERS_GID" "$ROOT/data"
sudo -n chmod 0755 "$ROOT/data"
sudo -n cp "$T/root.crt" "$ROOT/etc/urados/keys/test-root.crt"
sudo -n mkdir -p "$ROOT/run/app"
sudo -n chown 0:0 "$ROOT/run" "$ROOT/run/app"
sudo -n chmod 0755 "$ROOT/run"
sudo -n chmod 0711 "$ROOT/run/app"

# The device interpreter: a static, root-owned, non-writable stand-in.
gcc -static -O2 -Wall -o "$T/pyfake" "$HERE/tests/pyfake.c"
sudo -n mkdir -p "$ROOT/urados/bin"
sudo -n install -o 0 -g 0 -m 0755 "$T/pyfake" "$ROOT/urados/bin/python3"

echo "== build a PyApp package with pyappc"
expect_ok "pyappc builds the SQLite3/ctypes example into a signed package" \
    "$PYAPPC" build "$EXAMPLE" "$T/sqlitepy-1.0.0.zip" \
    --name sqlitepy --version 1.0.0 \
    --key "$T/company.key" --cert "$T/company-chain.pem" --urdev "$URDEV"
expect_ok "the PyApp package verifies against the trusted CA root" \
    "$URPKG" --root "$ROOT" verify "$T/sqlitepy-1.0.0.zip"
expect_ok "verify reports the .pyz as the manifest entry" sh -c \
    "'$URPKG' --root '$ROOT' verify '$T/sqlitepy-1.0.0.zip' | grep -q 'entry apps/SQLiteCtypes.pyz'"

# The bundled code must run under a real Python 3 (the host one, here).
rm -rf "$T/stage" && mkdir -p "$T/stage"
(cd "$T/stage" && unzip -q "$T/sqlitepy-1.0.0.zip")
expect_ok "the .pyz runs under real python3 with its bundled lib/" sh -c \
    "python3 -I -B '$T/stage/app/SQLiteCtypes.pyz' > '$T/real.log' 2>&1 && grep -q '^sqlite3=.* ctypes=libc.so.6 pid=[0-9]*\$' '$T/real.log'"

echo "== urdev refuses a malformed .pyz"
rm -rf "$T/badpyz" && "$URDEV" init "$T/badpyz" badpyz 1.0.0 >/dev/null
sed -i 's#apps/badpyz#apps/badpyz.pyz#' "$T/badpyz/manifest.xml"
printf '#!/bin/sh\necho not-a-zipapp\n' > "$T/badpyz/app/badpyz.pyz"
expect_fail "urdev check refuses a .pyz that is not a zip archive" "$URDEV" check "$T/badpyz"
expect_fail "urdev pack refuses a .pyz that is not a zip archive" \
    "$URDEV" pack "$T/badpyz" "$T/badpyz.zip" --key "$T/company.key" --cert "$T/company-chain.pem"
expect_grep "the refusal names the zipapp problem" "not a Python zipapp" "$T/last.log"

rm -rf "$T/nomain" && "$URDEV" init "$T/nomain" nomain 1.0.0 >/dev/null
sed -i 's#apps/nomain#apps/nomain.pyz#' "$T/nomain/manifest.xml"
python3 -c "import zipfile; z=zipfile.ZipFile('$T/nomain/app/nomain.pyz','w'); z.writestr('lib.py','x=1\n'); z.close()"
expect_fail "urdev refuses a zipapp with no __main__ entry point" \
    "$URDEV" pack "$T/nomain" "$T/nomain.zip" --key "$T/company.key" --cert "$T/company-chain.pem"
expect_grep "the refusal names the missing entry point" "no __main__" "$T/last.log"

echo "== install and start through the device interpreter"
expect_ok "install the PyApp package" sudo -n "$URPKG" --root "$ROOT" install "$T/sqlitepy-1.0.0.zip"
SQL_UID=$(awk -F: '$1=="sqlitepy"{print $3}' "$ROOT/etc/passwd")
expect_ok "start the PyApp with two arguments" \
    sudo -n "$URPKG" --root "$ROOT" start sqlitepy one two
sudo -n "$URPKG" --root "$ROOT" start sqlitepy one two >"$T/start.log" 2>&1
expect_grep "the device interpreter is run" "^interp=/urados/bin/python3$" "$T/start.log"
expect_grep "the interpreter gets -I (isolated mode)" "^argv1=-I$" "$T/start.log"
expect_grep "the interpreter gets -B (no bytecode writes)" "^argv2=-B$" "$T/start.log"
expect_grep "the .pyz runtime path is the interpreter's script" \
    "^argv3=/run/app/sqlitepy/SQLiteCtypes.pyz$" "$T/start.log"
expect_grep "app arguments follow the .pyz path" "^argv4=one$" "$T/start.log"
expect_grep "the second app argument is passed" "^argv5=two$" "$T/start.log"
expect_grep "argc counts the interpreter flags and arguments" "^argc=6$" "$T/start.log"
expect_grep "the interpreter runs as the app UID" "^uid=$SQL_UID$" "$T/start.log"
expect_grep "the interpreter runs with no_new_privs" "^no_new_privs=1$" "$T/start.log"
expect_grep "the verified .pyz is readable by the interpreter" "^entry_readable$" "$T/start.log"
ENV_LINES=$(grep '^env=' "$T/start.log" | tr '\n' ' ')
expect_eq "the environment is cleared to the four urpkg variables" \
    "env=PATH env=USER env=HOME env=LANG " "$ENV_LINES"

echo "== the publisher's shebang is ignored"
# A publisher could point the #! line anywhere. urpkg must ignore it and still
# run the .pyz through the device interpreter.
rm -rf "$T/evil" && "$URDEV" init "$T/evil" evilpy 1.0.0 >/dev/null
sed -i 's#apps/evilpy#apps/evilpy.pyz#' "$T/evil/manifest.xml"
python3 - "$T/stage/app/SQLiteCtypes.pyz" "$T/evil/app/evilpy.pyz" <<'PYEOF'
import sys
src, dst = sys.argv[1], sys.argv[2]
data = open(src, 'rb').read()
body = data[data.index(b'\n') + 1:]          # drop the original #! line
open(dst, 'wb').write(b'#!/bin/evil-interpreter\n' + body)
PYEOF
expect_ok "a .pyz with a hostile shebang still packs (zip data follows the #! line)" \
    "$URDEV" pack "$T/evil" "$T/evilpy-1.0.0.zip" --key "$T/company.key" --cert "$T/company-chain.pem"
expect_ok "install the package with the hostile shebang" \
    sudo -n "$URPKG" --root "$ROOT" install "$T/evilpy-1.0.0.zip"
sudo -n "$URPKG" --root "$ROOT" start evilpy >"$T/evil-start.log" 2>&1 || true
expect_grep "the hostile shebang is not used: the device interpreter runs instead" \
    "^interp=/urados/bin/python3$" "$T/evil-start.log"
expect_grep "the hostile interpreter path never runs" "^argv1=-I$" "$T/evil-start.log"

echo "== --python selects another trusted interpreter"
mkdir -p "$T/alt" && cp "$T/pyfake" "$T/alt/python3"
sudo -n mkdir -p "$ROOT/opt/py/bin"
sudo -n install -o 0 -g 0 -m 0755 "$T/alt/python3" "$ROOT/opt/py/bin/python3"
sudo -n "$URPKG" --root "$ROOT" --python /opt/py/bin/python3 start sqlitepy one >"$T/alt.log" 2>&1
expect_grep "--python runs the selected interpreter" "^interp=/opt/py/bin/python3$" "$T/alt.log"

echo "== the interpreter is refused unless it is trusted"
expect_fail "a relative --python path is refused" \
    sudo -n "$URPKG" --root "$ROOT" --python python3 start sqlitepy
expect_fail "a missing interpreter is refused" sh -c \
    "sudo -n mv '$ROOT/urados/bin/python3' '$ROOT/urados/bin/python3.off' && \
     sudo -n '$URPKG' --root '$ROOT' start sqlitepy; rc=\$?; \
     sudo -n mv '$ROOT/urados/bin/python3.off' '$ROOT/urados/bin/python3'; exit \$rc"
expect_grep "the missing interpreter error is clear" "is missing or not a regular file" "$T/last.log"
expect_fail "a group-writable interpreter is refused" sh -c \
    "sudo -n chmod 0775 '$ROOT/urados/bin/python3' && \
     sudo -n '$URPKG' --root '$ROOT' start sqlitepy; rc=\$?; \
     sudo -n chmod 0755 '$ROOT/urados/bin/python3'; exit \$rc"
expect_grep "the writable-interpreter error is clear" "root-owned, executable" "$T/last.log"
expect_fail "an interpreter owned by an app account is refused" sh -c \
    "sudo -n chown $SQL_UID '$ROOT/urados/bin/python3' && \
     sudo -n '$URPKG' --root '$ROOT' start sqlitepy; rc=\$?; \
     sudo -n chown 0:0 '$ROOT/urados/bin/python3'; exit \$rc"
expect_ok "start works again once the interpreter is restored" \
    sudo -n "$URPKG" --root "$ROOT" start sqlitepy one

echo
echo "passed: $PASS  failed: $FAIL"
[ "$FAIL" -eq 0 ]
