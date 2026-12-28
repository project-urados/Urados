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
    mkdir -p "$dir/data/system/etc/network"
    cat > "$dir/data/system/etc/network/netd.conf"
    echo "$dir"
}

# ---- uinit-netd: options ------------------------------------------------
expect_status 0 "$NETD" --help;     expect_text "Usage: uinit-netd"
expect_status 0 "$NETD" --version;  expect_text "uinit-netd 0.3.0"
expect_status 64 "$NETD" --bogus;   expect_text "Usage: uinit-netd"
expect_status 64 "$NETD" --root;    expect_text "Usage"

# ---- uinit-netd: defaults and valid configuration -----------------------
root=$(mktemp -d "$TMP/empty.XXXX")
expect_status 0 "$NETD" --root "$root" --check
expect_text "method: dhcp"
expect_text "interface: auto"
expect_text "ipv6: auto"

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

# Search domains: space-separated list and single-domain form.
root=$(write_conf search <<'EOF'
method = static
address = 10.0.0.1/24
dns = 10.0.0.2
search = corp.example example.org
domain = internal.example
EOF
)
expect_status 0 "$NETD" --root "$root" --check
expect_text "search: corp.example"
expect_text "search: example.org"
expect_text "search: internal.example"

# Dual-stack static: IPv6 address/gateway plus mixed-family DNS.
root=$(write_conf static6 <<'EOF'
interface = auto
method = static
address = 192.0.2.10/24
gateway = 192.0.2.1
address6 = 2001:db8:1::10/64
gateway6 = fe80::1
dns = 192.0.2.53
dns = 2001:db8:1::53
dns = fe80::53%eth0
EOF
)
expect_status 0 "$NETD" --root "$root" --check
expect_text "address6: 2001:db8:1::10/64"
expect_text "gateway6: fe80::1"
expect_text "dns: 2001:db8:1::53"
expect_text "dns: fe80::53%eth0"

# IPv6 modes with DHCP.
root=$(write_conf dhcp_ipv6_off <<'EOF'
method = dhcp
ipv6 = off
EOF
)
expect_status 0 "$NETD" --root "$root" --check
expect_text "ipv6: off"

root=$(write_conf dhcp_ipv6_slaac <<'EOF'
method = dhcp
ipv6 = slaac
EOF
)
expect_status 0 "$NETD" --root "$root" --check
expect_text "ipv6: slaac"

# Explicit dns = with DHCP pins the servers instead of using learned ones.
root=$(write_conf dhcp_pinned_dns <<'EOF'
method = dhcp
dns = 1.1.1.1
dns = 2606:4700:4700::1111
search = pinned.example
EOF
)
expect_status 0 "$NETD" --root "$root" --check
expect_text "dns: 1.1.1.1"
expect_text "dns: 2606:4700:4700::1111"
expect_text "search: pinned.example"

# Static IPv4 with SLAAC IPv6.
root=$(write_conf static_slaac <<'EOF'
method = static
address = 10.0.0.1/24
ipv6 = slaac
dns = 10.0.0.2
EOF
)
expect_status 0 "$NETD" --root "$root" --check
expect_text "ipv6: slaac"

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
bad bad_prefix6   "address6 must be"          'method = static
address = 10.0.0.1/24
address6 = 2001:db8::1/129
dns = 10.0.0.2'
bad bad_addr6     "address6 must be"          'method = static
address = 10.0.0.1/24
address6 = not-an-ip/64
dns = 10.0.0.2'
bad bad_gw6       "bad gateway6"              'method = static
address = 10.0.0.1/24
gateway6 = 10.0.0.1
dns = 10.0.0.2'
bad bad_ipv6      "ipv6 must be"              'ipv6 = always'
bad static6_now6  "ipv6 = static requires"    'method = static
address = 10.0.0.1/24
ipv6 = static
dns = 10.0.0.2'
bad dhcp_addr6    "require method = static"   'method = dhcp
address6 = 2001:db8::1/64'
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
bad bad_search    "bad search domain"         'method = static
address = 10.0.0.1/24
dns = 10.0.0.2
search = -bad.example'
bad search_many   "too many search domains"   'method = static
address = 10.0.0.1/24
dns = 10.0.0.2
search = a.example b.example c.example d.example e.example f.example g.example'

# ---- uinit-resolved -----------------------------------------------------
expect_status 0 "$RESOLVED" --help;    expect_text "Usage: uinit-resolved"
expect_status 0 "$RESOLVED" --version; expect_text "uinit-resolved 0.4.0"
expect_status 64 "$RESOLVED" --listen not-an-address
expect_status 64 "$RESOLVED" --listen 127.0.0.1:0
expect_status 64 "$RESOLVED" --listen [::1]:0
expect_status 64 "$RESOLVED" --listen '[::1'
expect_status 64 "$RESOLVED" --unknown
expect_status 64 "$RESOLVED" --dnssec=bogus
expect_status 64 "$RESOLVED" --cache-size=-1
expect_status 64 "$RESOLVED" --cache-size=99999
expect_status 64 "$RESOLVED" --cache-size=abc

root=$(mktemp -d "$TMP/res_empty.XXXX")
expect_status 0 "$RESOLVED" --root "$root" --check
expect_text "upstream servers: 0"
expect_text "cache-size: 1024"
expect_text "dnssec: opportunistic"

root=$(mktemp -d "$TMP/res_two.XXXX")
mkdir -p "$root/run/network"
printf 'nameserver 192.0.2.53\n# comment\nnameserver 198.51.100.53\n' \
    > "$root/run/network/upstream-dns.conf"
expect_status 0 "$RESOLVED" --root "$root" --check
expect_text "upstream servers: 2"

# Cache and DNSSEC options are reported by --check.
expect_status 0 "$RESOLVED" --root "$root" --cache-size=0 --check
expect_text "cache-size: 0"
expect_status 0 "$RESOLVED" --root "$root" --no-cache --check
expect_text "cache-size: 0"
expect_status 0 "$RESOLVED" --root "$root" --cache-size 256 --check
expect_text "cache-size: 256"
expect_status 0 "$RESOLVED" --root "$root" --dnssec=off --check
expect_text "dnssec: off"
expect_status 0 "$RESOLVED" --root "$root" --no-dnssec --check
expect_text "dnssec: off"
expect_status 0 "$RESOLVED" --root "$root" --dnssec validate --check
expect_text "dnssec: validate"

# IPv6 listen forms and scoped/link-local upstreams.
expect_status 0 "$RESOLVED" --root "$root" --listen '[::1]:5353' --check
expect_status 0 "$RESOLVED" --root "$root" --listen '::1' --check
expect_status 0 "$RESOLVED" --root "$root" --listen '127.0.0.1:5353' --check

root=$(mktemp -d "$TMP/res_v6.XXXX")
mkdir -p "$root/run/network"
printf 'nameserver fe80::1%%v0\nnameserver 2001:db8::53\nnameserver 10.99.0.1\n' \
    > "$root/run/network/upstream-dns.conf"
expect_status 0 "$RESOLVED" --root "$root" --check
expect_text "upstream servers: 3"
expect_text "upstream: fe80::1%v0"
expect_text "upstream: 2001:db8::53"

echo "network unit tests passed"
