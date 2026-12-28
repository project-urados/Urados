#!/bin/sh
# Wireless configuration and option-parsing tests. --check never touches
# the network and exercises the built-in WPA/WPA2-Personal/open backend.
set -eu

HERE=$(cd "$(dirname "$0")/.." && pwd)
WIRELESSD="$HERE/build/uinit-wirelessd"
SCAN="$HERE/build/uinit-wlan-scan"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

fail() { echo "test_wireless_units: FAIL: $*" >&2; exit 1; }

expect_status() {
    want=$1; shift
    set +e
    out=$("$@" 2>&1)
    got=$?
    set -e
    [ "$got" -eq "$want" ] || fail "expected status $want, got $got: $*\n$out"
    LAST_OUT=$out
}

expect_text() {
    printf '%s\n' "$LAST_OUT" | grep -F -- "$1" >/dev/null ||
        fail "missing '$1' in output: $LAST_OUT"
}

write_conf() {
    dir="$TMP/$1"
    mkdir -p "$dir/data/system/etc/network"
    cat > "$dir/data/system/etc/network/wirelessd.conf"
    echo "$dir"
}

# ---- uinit-wirelessd: options -------------------------------------------
expect_status 0 "$WIRELESSD" --help;     expect_text "Usage: uinit-wirelessd"
expect_status 0 "$WIRELESSD" --version;  expect_text "uinit-wirelessd 0.2.0"
expect_status 64 "$WIRELESSD" --bogus;   expect_text "Usage: uinit-wirelessd"
expect_status 64 "$WIRELESSD" --root;    expect_text "Usage"

# ---- uinit-wirelessd: defaults and valid configurations -----------------
root=$(mktemp -d "$TMP/empty.XXXX")
expect_status 0 "$WIRELESSD" --root "$root" --check
expect_text "interface: auto"
expect_text "engine: built-in hostap (WPA/WPA2-Personal, open)"
expect_text "networks: 0"
expect_text "scan_mode: on-demand"

root=$(write_conf psk <<'EOF'
interface = wlan0
connect_timeout = 45
network {
    ssid = "HomeNet"
    keymgmt = WPA-PSK
    psk = "correct horse battery staple"
    priority = 10
}
EOF
)
expect_status 0 "$WIRELESSD" --root "$root" --check
expect_text "interface: wlan0"
expect_text "connect_timeout: 45"
expect_text "engine: built-in hostap (WPA/WPA2-Personal, open)"
expect_text "networks: 1"
expect_text "ssid=HomeNet"
expect_text "keymgmt=WPA-PSK"
expect_text "priority=10"

# Secrets must never appear in --check output.
case "$LAST_OUT" in
    *"correct horse"*) fail "--check leaked the PSK" ;;
esac

# Open networks are explicitly supported (NONE); WPA-PSK is the shared
# configuration mode for WPA/WPA2-Personal, negotiated against the AP.
root=$(write_conf open <<'EOF'
network {
    ssid = "Cafe_Guest"
    keymgmt = NONE
}
EOF
)
expect_status 0 "$WIRELESSD" --root "$root" --check
expect_text "networks: 1"
expect_text "ssid=Cafe_Guest"
expect_text "keymgmt=NONE"

# Raw 64-hex PSK, BSSID pinning, periodic scanning.
root=$(write_conf rawpsk <<'EOF'
scan_mode = periodic
scan_interval = 120
autoreconnect = no
network {
    ssid = "PinnedNet"
    bssid = aa:bb:cc:dd:ee:ff
    psk = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
}
EOF
)
expect_status 0 "$WIRELESSD" --root "$root" --check
expect_text "scan_mode: periodic"
expect_text "scan_interval: 120"
expect_text "autoreconnect: no"
expect_text "bssid=aa:bb:cc:dd:ee:ff"
expect_text "keymgmt=WPA-PSK"

# ---- uinit-wirelessd: rejected configuration ----------------------------
bad() {
    label=$1; expected=$2; body=$3
    root=$(printf '%s\n' "$body" | write_conf "bad_$label")
    expect_status 78 "$WIRELESSD" --root "$root" --check
    expect_text "$expected"
}

bad unknown_key    "unknown key"               'hostname = box'
bad no_equals      "expected key = value"      'interface wlan0'
bad bad_iface      "bad interface name"        'interface = a/b'
bad bad_timeout_lo "connect_timeout must be"   'connect_timeout = 2'
bad bad_timeout_hi "connect_timeout must be"   'connect_timeout = 999'
bad bad_scan_mode  "scan_mode must be"         'scan_mode = always'
bad bad_interval   "scan_interval must be"     'scan_interval = 5'
bad bad_bool       "autoreconnect must be"     'autoreconnect = maybe'
bad stray_brace    "outside network block"     '}'
bad unclosed       "not closed"                'network {
    ssid = "X"
    psk = "password123"'
bad no_ssid        "valid ssid"                'network {
    psk = "password123"
}'
bad short_psk      "psk must be"               'network {
    ssid = "X"
    psk = "short"
}'
bad bad_bssid      "bssid must be"             'network {
    ssid = "X"
    bssid = not-a-mac
    psk = "password123"
}'
bad bad_keymgmt    "keymgmt must be WPA-PSK or NONE" 'network {
    ssid = "X"
    keymgmt = WPS
}'
bad reject_wep     "WEP is unsupported by the built-in backend" 'network {
    ssid = "Legacy"
    keymgmt = WEP
}'
bad reject_wep_key "WEP settings are unsupported by the built-in backend" 'network {
    ssid = "Legacy"
    wep_key0 = "abcde"
}'
bad reject_eap     "WPA-EAP is unsupported by the built-in backend" 'network {
    ssid = "CorpNet"
    keymgmt = WPA-EAP
}'
bad reject_eap_fields "WPA-EAP settings are unsupported by the built-in backend" 'network {
    ssid = "CorpNet"
    identity = "user@example.com"
}'
bad removed_supplicant "supplicant setting removed" 'supplicant = /usr/sbin/wpa_supplicant'
bad unknown_net    "unknown network key"       'network {
    ssid = "X"
    frobnicate = yes
}'

# ---- uinit-wlan-scan: options (binary optional in the build) ------------
if [ -x "$SCAN" ]; then
    expect_status 0 "$SCAN" --help;    expect_text "Usage: uinit-wlan-scan"
    expect_status 0 "$SCAN" --version; expect_text "uinit-wlan-scan 0.1.0"
    expect_status 64 "$SCAN" --bogus;  expect_text "Usage: uinit-wlan-scan"
fi

echo "wireless unit tests passed"
