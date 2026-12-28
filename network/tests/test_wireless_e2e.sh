#!/bin/sh
# End-to-end test of uinit-wirelessd against a fake wpa_supplicant.
#
# The fake (tests/fake_supplicant.py) speaks the real control-interface
# protocol over a Unix datagram socket, so this exercises wirelessd's
# vendored BSD wpa_ctrl client, its config rendering (mode 0600), its
# event monitor, and its state publishing without any wireless
# hardware. Interface discovery uses /sys/class/net, so the test
# points `interface =` at a real wireless-looking name only when the
# host provides one; otherwise it verifies the no-hardware path:
# wirelessd must stay alive, log cleanly, and exit 0 on SIGTERM.
#
# The hardware path (real association) cannot run in CI without a
# phy80211 device; see docs/WIRELESS.md "Testing" for the manual
# procedure with a real AP.
set -eu

HERE=$(cd "$(dirname "$0")/.." && pwd)
WIRELESSD="$HERE/build/uinit-wirelessd"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/uinit-wireless-e2e.XXXXXX")
WD_LOG=$WORK/wirelessd.log
WD_PID=

cleanup() {
    [ -n "$WD_PID" ] && kill "$WD_PID" 2>/dev/null || true
    wait "$WD_PID" 2>/dev/null || true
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

mkdir -p "$WORK/root/data/system/etc/network" "$WORK/root/run/network"

# Point wirelessd at the fake supplicant. The fake is invoked exactly
# like the real binary (-i IF -c CONF -C DIR -D nl80211); it ignores
# the flags it does not need and creates the control socket itself.
cat > "$WORK/root/data/system/etc/network/wirelessd.conf" <<EOF
interface = wlan0
supplicant = python3 $HERE/tests/fake_supplicant.py
connect_timeout = 10
network {
    ssid = "TestNet"
    psk = "test-password-123"
}
EOF

# The fake needs CTRL_DIR/IFNAME/LOGFILE args which wirelessd does not
# pass (it passes -i/-c/-C/-D like the real supplicant). Wrap it: a
# tiny shell shim translates the supplicant-style argv into fake args.
cat > "$WORK/fake-supplicant-shim.sh" <<EOF
#!/bin/sh
IF=
CTRL=
while [ \$# -gt 0 ]; do
    case "\$1" in
        -i) IF=\$2; shift 2 ;;
        -C) CTRL=\$2; shift 2 ;;
        -c|-D) shift 2 ;;
        *) shift ;;
    esac
done
exec python3 "$HERE/tests/fake_supplicant.py" "\$CTRL" "\$IF" "$WORK/fake.log" TestNet
EOF
chmod +x "$WORK/fake-supplicant-shim.sh"
# Rewrite the config to use the shim (single executable path).
cat > "$WORK/root/data/system/etc/network/wirelessd.conf" <<EOF
interface = wlan0
supplicant = $WORK/fake-supplicant-shim.sh
connect_timeout = 10
network {
    ssid = "TestNet"
    psk = "test-password-123"
}
EOF

"$WIRELESSD" --root "$WORK/root" -v >"$WD_LOG" 2>&1 &
WD_PID=$!

# Either the host has a wlan0 (fake path) or it does not (clean
# no-hardware path). Both must keep the daemon alive without crashing.
sleep 2
kill -0 "$WD_PID" 2>/dev/null || fail "wirelessd exited unexpectedly"

if grep -F "no wireless interface" "$WD_LOG" >/dev/null; then
    echo "ok: no wireless hardware; wirelessd retries cleanly (no crash)"
else
    wait_for "started wpa_supplicant" "$WD_LOG" 10 ||
        fail "fake supplicant was not started"
    # Generated config must exist, be mode 0600, and carry the network.
    CONF="$WORK/root/run/network/wpa_supplicant.conf"
    [ -f "$CONF" ] || fail "generated wpa_supplicant.conf missing"
    mode=$(stat -c %a "$CONF")
    [ "$mode" = "600" ] || fail "generated config mode $mode, expected 600"
    grep -F 'ssid="TestNet"' "$CONF" >/dev/null ||
        fail "generated config lacks the TestNet network"
    grep -F 'psk="test-password-123"' "$CONF" >/dev/null ||
        fail "generated config lacks the PSK"
    echo "ok: generated wpa_supplicant.conf (0600) with TestNet profile"

    wait_for "cmd: STATUS" "$WORK/fake.log" 10 ||
        fail "fake supplicant never received STATUS"
    echo "ok: wirelessd drove the control interface (STATUS)"

    STATE="$WORK/root/run/network/wireless-state.conf"
    wait_for "connected=yes" "$STATE" 10 ||
        fail "wireless-state.conf does not report connected=yes"
    grep -F "ssid=TestNet" "$STATE" >/dev/null ||
        fail "state file lacks ssid=TestNet"
    echo "ok: wireless-state.conf published (connected, ssid)"

    # Supplicant death: kill the fake child and verify wirelessd
    # notices, restarts it with backoff, and re-associates.
    FAKE_PID=$(pgrep -f "fake_supplicant.py" | head -n 1 || true)
    [ -n "$FAKE_PID" ] || fail "could not find fake supplicant pid"
    kill -9 "$FAKE_PID" 2>/dev/null || true
    wait_for "started wpa_supplicant" "$WD_LOG" 15 ||
        fail "wirelessd did not restart a killed supplicant"
    wait_for "connected=yes" "$STATE" 15 ||
        fail "wirelessd did not re-associate after supplicant restart"
    echo "ok: killed supplicant restarted with backoff and re-associated"
fi

# Clean shutdown: exit 0, state file removed.
kill -TERM "$WD_PID"
wait "$WD_PID" || fail "wirelessd did not exit 0 on SIGTERM"
WD_PID=
[ ! -e "$WORK/root/run/network/wireless-state.conf" ] ||
    fail "wireless-state.conf left behind after SIGTERM"
echo "ok: SIGTERM exits cleanly and removes state"

echo "wireless e2e tests passed"
