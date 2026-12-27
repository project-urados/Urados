#!/bin/sh
# Configuration and option-parsing tests. Performs no network changes: every
# invocation uses --check, --help, --version, or invalid arguments.
set -eu

HERE=$(cd "$(dirname "$0")/.." && pwd)
NETD="$HERE/build/uinit-netd"
RESOLVED="$HERE/build/uinit-resolved"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

fail() { echo "test_units: FAIL: $*" >&2; exit 1; }

# expect_status CODE COMMAND...   — runs the command, checks the exit status.
expect_status() {
    want=$1; shift
    set +e
    out=$("$@" 2>&1)
    got=$?
    set -e
    [ "$got" -eq "$want" ] || fail "expected status $want, got $got: $*
$out"
    LAST_OUT=$out
}

expect_text() {
    printf '%s\n' "$LAST_OUT" | grep -F -- "$1" >/dev/null ||
        fail "missing '$1' in output: $LAST_OUT"
}

# write_conf NAME < contents — writes a netd.conf under $TMP/NAME.
write_conf() {
    dir="$TMP/$1"
    mkdir -p "$dir/urados/etc/urados/network"
    cat > "$dir/urados/etc/urados/network/netd.conf"
    echo "$dir"
}

# ---- uinit-netd: options ------------------------------------------------
expect_status 0 "$NETD" --help;     expect_text "Usage: uinit-netd"
expect_status 0 "$NETD" --version;  expect_text "uinit-netd 0.2.0"
expect_status 64 "$NETD" --bogus;   expect_text "Usage: uinit-netd"
expect_status 64 "$NETD" --root;    expect_text "Usage"

# ---- uinit-netd: defaults and valid configuration -----------------------
root=$(mktemp -d "$TMP/empty.XXXX")
expect_status 0 "$NETD" --root "$root" --check
expect_text "method: dhcp"
expect_text "interface: auto"

root=$(write_conf dhcp <<'EOF'
# DHCP on a named link
interface = eth0
method = dhcp
dhcp_timeout = 7
EOF
)
expect_status 0 "$NETD" --root "$root" --check
expect_text "interface: eth0"
expect_text "dhcp_timeout: 7"

root=$(write_conf static <<'EOF'
interface = auto
method = static
address = 192.0.2.10/24
gateway = 192.0.2.1
dns = 192.0.2.53
dns = 198.51.100.53
EOF
)
expect_status 0 "$NETD" --root "$root" --check
expect_text "address: 192.0.2.10/24"
expect_text "gateway: 192.0.2.1"
expect_text "dns: 198.51.100.53"

# Static without gateway is allowed (link-local only routing).
root=$(write_conf static_nogw <<'EOF'
method = static
address = 10.1.2.3/16
dns = 10.1.0.1
EOF
)
expect_status 0 "$NETD" --root "$root" --check

# ---- uinit-netd: rejected configuration ---------------------------------
bad() {
    label=$1; expected=$2; body=$3
    root=$(printf '%s\n' "$body" | write_conf "bad_$label")
    expect_status 78 "$NETD" --root "$root" --check
    expect_text "$expected"
}

bad unknown_key   "unknown key"               'hostname = box'
bad no_equals     "expected key = value"      'method dhcp'
bad bad_method    "method must be dhcp"       'method = wifi'
bad bad_iface     "bad interface name"        'interface = a/b'
bad bad_prefix    "address must be"           'method = static
address = 10.0.0.1/33
dns = 10.0.0.2'
bad bad_addr      "address must be"           'method = static
address = 10.0.0.300/24
dns = 10.0.0.2'
bad static_noaddr "requires address"          'method = static
dns = 10.0.0.2'
bad static_nodns  "requires at least one dns" 'method = static
address = 10.0.0.1/24'
bad dhcp_static   "require method = static"   'address = 10.0.0.1/24'
bad timeout_zero  "dhcp_timeout must be"      'dhcp_timeout = 0'
bad timeout_big   "dhcp_timeout must be"      'dhcp_timeout = 999'
bad dns_bad       "dns must be"               'method = static
address = 10.0.0.1/24
dns = not-an-ip'
bad dns_too_many  "max 4"                     'method = static
address = 10.0.0.1/24
dns = 10.0.0.1
dns = 10.0.0.2
dns = 10.0.0.3
dns = 10.0.0.4
dns = 10.0.0.5'

# ---- uinit-resolved -----------------------------------------------------
expect_status 0 "$RESOLVED" --help;    expect_text "Usage: uinit-resolved"
expect_status 0 "$RESOLVED" --version; expect_text "uinit-resolved 0.2.0"
expect_status 64 "$RESOLVED" --listen not-an-address
expect_status 64 "$RESOLVED" --listen 127.0.0.1:0
expect_status 64 "$RESOLVED" --unknown

root=$(mktemp -d "$TMP/res_empty.XXXX")
expect_status 0 "$RESOLVED" --root "$root" --check
expect_text "upstream servers: 0"

root=$(mktemp -d "$TMP/res_two.XXXX")
mkdir -p "$root/run/network"
printf 'nameserver 192.0.2.53\n# comment\nnameserver 198.51.100.53\n' \
    > "$root/run/network/upstream-dns.conf"
expect_status 0 "$RESOLVED" --root "$root" --check
expect_text "upstream servers: 2"

echo "network unit tests passed"
