#!/bin/sh
# Hardware-free smoke test of uinit-wirelessd's embedded hostap backend.
# A deliberately absent interface exercises startup failure/retry and clean
# shutdown without depending on Wi-Fi hardware or launching wpa_supplicant.
set -eu

HERE=$(cd "$(dirname "$0")/.." && pwd)
WIRELESSD="$HERE/build/uinit-wirelessd"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/uinit-wireless-e2e.XXXXXX")
WD_LOG=$WORK/wirelessd.log
WD_PID=

cleanup() {
    if [ -n "$WD_PID" ]; then
        kill "$WD_PID" 2>/dev/null || true
        wait "$WD_PID" 2>/dev/null || true
    fi
    rm -rf "$WORK"
}
trap cleanup EXIT

fail() {
    echo "test_wireless_e2e: FAIL: $*" >&2
    [ -f "$WD_LOG" ] && { echo "--- wirelessd.log" >&2; cat "$WD_LOG" >&2; }
    exit 1
}

wait_for() {
    i=0
    while [ "$i" -lt $(( $3 * 10 )) ]; do
        if [ -f "$2" ] && grep -F -- "$1" "$2" >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.1
        i=$((i + 1))
    done
    return 1
}

# Choose a short valid interface name and prove it is absent from this host.
index=0
while [ "$index" -lt 100 ]; do
    TEST_IF="uwt$index"
    [ ! -e "/sys/class/net/$TEST_IF" ] && break
    index=$((index + 1))
done
[ "$index" -lt 100 ] || fail "could not find a deliberately nonexistent test interface"

mkdir -p "$WORK/root/data/system/etc/network" "$WORK/bin"
cat > "$WORK/root/data/system/etc/network/wirelessd.conf" <<EOF
interface = $TEST_IF
network {
    ssid = Test"Net
    psk = pass"word\key123
}
EOF

# If an external backend is accidentally invoked by name, leave a durable
# marker so the test fails. The expected embedded backend never executes it.
cat > "$WORK/bin/wpa_supplicant" <<EOF
#!/bin/sh
printf '%s\\n' "\$*" >> "$WORK/external-supplicant.log"
exit 127
EOF
chmod +x "$WORK/bin/wpa_supplicant"

PATH="$WORK/bin:$PATH" "$WIRELESSD" --root "$WORK/root" -v >"$WD_LOG" 2>&1 &
WD_PID=$!

wait_for "started embedded hostap engine on $TEST_IF" "$WD_LOG" 10 ||
    fail "daemon did not attempt to start its embedded backend"
[ -f "$WORK/root/run/network/wireless-engine.conf" ] ||
    fail "wireless-engine.conf was not generated"
grep -F 'ssid=P"Test\"Net"' "$WORK/root/run/network/wireless-engine.conf" >/dev/null ||
    fail "SSID quotes were not escaped for the embedded engine"
grep -F 'psk="pass"word\key123"' "$WORK/root/run/network/wireless-engine.conf" >/dev/null ||
    fail "PSK punctuation was not preserved for the embedded engine"
wait_for "embedded hostap engine failed during startup" "$WD_LOG" 10 ||
    fail "embedded hostap engine did not reach a startup result"
if grep -F 'Failed to read or parse configuration' "$WD_LOG" >/dev/null; then
    fail "hostap rejected the generated engine configuration"
fi
kill -0 "$WD_PID" 2>/dev/null || fail "wirelessd exited before SIGTERM"

kill -TERM "$WD_PID" || fail "could not send SIGTERM to wirelessd"
wait "$WD_PID" || fail "wirelessd did not exit 0 on SIGTERM"
WD_PID=

grep -F "stopped" "$WD_LOG" >/dev/null || fail "clean shutdown was not logged"
[ ! -e "$WORK/root/run/network/wireless-state.conf" ] ||
    fail "wireless-state.conf left behind after SIGTERM"
[ ! -e "$WORK/external-supplicant.log" ] ||
    fail "external wpa_supplicant was spawned"

echo "ok: hostap accepted the generated profile before hardware-free startup failure"
echo "ok: SIGTERM exits cleanly; no external supplicant was spawned"
echo "wireless e2e tests passed"
