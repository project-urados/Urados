#!/bin/sh
# End-to-end test of uinit-netd and uinit-resolved.
#
# Runs inside a private user + network namespace (unshare -rn), so no host
# interface, route, or file outside a temporary directory is touched. A veth
# pair links the daemon's client interface (v0) to a fake peer (v1) that runs
# DHCPv4, DNS, and IPv6 Router Advertisements (tests/fake_net_peer.py).
#
# No host route is added for the DHCP server: with strict reverse-path
# filtering the kernel would drop a UDP OFFER, so passing this test proves
# the AF_PACKET receive path in dhcp.c. The peer's link-local address is
# used as the SLAAC router; its SLAAC address on v0 must be in 2001:db8:1::/64.
#
# Skips with status 0 when unprivileged network namespaces are unavailable.
set -eu

HERE=$(cd "$(dirname "$0")/.." && pwd)
TESTS=$HERE/tests
NETD=$HERE/build/uinit-netd
RESOLVED=$HERE/build/uinit-resolved

if [ "${UINIT_NET_E2E_INNER:-}" != 1 ]; then
    if ! unshare -rn sh -c 'ip link add nettest0 type veth peer name nettest1' \
        >/dev/null 2>&1; then
        echo "network e2e tests skipped: unprivileged network namespaces unavailable"
        exit 0
    fi
    UINIT_NET_E2E_INNER=1 exec unshare -rn sh "$0" "$@"
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/uinit-net-e2e.XXXXXX")
PEER_LOG=$WORK/peer.log
NETD_LOG=$WORK/netd.log
PEER_PID=
NETD_PID=
RES_PID=

cleanup() {
    for p in "$NETD_PID" "$RES_PID" "$PEER_PID" "$PEER_NS_PID"; do
        [ -n "$p" ] && kill "$p" 2>/dev/null || true
    done
    wait 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT

fail() {
    echo "test_e2e: FAIL: $*" >&2
    for f in "$NETD_LOG" "$PEER_LOG"; do
        [ -f "$f" ] && { echo "--- $f" >&2; tail -n 40 "$f" >&2; }
    done
    echo "--- client namespace" >&2
    ip -4 addr show dev v0 >&2 || true
    ip -6 addr show dev v0 >&2 || true
    ip -4 route >&2 || true
    ip -6 route >&2 || true
    echo "--- peer namespace" >&2
    nsenter -t "${PEER_NS_PID:-1}" -n sh -c 'ip -4 addr show dev v1; ip -6 addr show dev v1; ip -4 route; ip -6 route' >&2 || true
    exit 1
}

# wait_for PATTERN FILE TIMEOUT_S — polls FILE for a fixed string.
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

# Retries CMD until it succeeds or TIMEOUT_S elapses.
eventually() {
    timeout_s=$1; shift
    i=0
    while [ "$i" -lt $(( timeout_s * 10 )) ]; do
        if "$@" >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.1
        i=$((i + 1))
    done
    return 1
}

has_addr()   { ip -4 addr show dev v0 | grep -F "inet $1/" >/dev/null; }
no_addr()    { ! ip -4 addr show dev v0 | grep -F "inet " >/dev/null; }
has_default() { ip -4 route show default dev v0 | grep -F "$1" >/dev/null; }
no_default() { ! ip -4 route show default dev v0 | grep -F "default" >/dev/null; }

# Succeeds when v0 has a non-link-local IPv6 address in $1/prefix.
has_addr6() {
    ip -6 addr show dev v0 | grep -F "inet6 $1" >/dev/null
}
has_default6() {
    ip -6 route show default dev v0 2>/dev/null | grep -F "via $1" >/dev/null
}
no_default6() { ! ip -6 route show default dev v0 2>/dev/null | grep -F "default" >/dev/null; }
no_global6() {
    ! ip -6 addr show dev v0 | grep "inet6" | grep -v "fe80::" | grep -q .
}

start_netd() {
    : > "$NETD_LOG"
    "$NETD" --root "$WORK/root" -v >>"$NETD_LOG" 2>&1 &
    NETD_PID=$!
}

stop_netd() {
    kill -TERM "$NETD_PID"
    wait "$NETD_PID" 2>/dev/null || true
    NETD_PID=
}

# ---- topology -----------------------------------------------------------
# The client (v0) and the peer (v1) must sit in separate network namespaces,
# as a real DHCP server would be on another host. If both ends share one
# stack, the kernel uses the peer's own address as the source of packets
# leaving v0, and the peer drops them as its own traffic.
ip link set lo up
ip link add v0 type veth peer name v1
ip link set v0 up

# The peer namespace holds only v1 and the fake server's address.
unshare -n sleep 3600 &
PEER_NS_PID=$!
sleep 0.2
ip link set v1 netns "$PEER_NS_PID"
nsenter -t "$PEER_NS_PID" -n sh -c 'ip link set lo up; ip addr add 10.99.0.1/24 dev v1; ip link set v1 up'
# Deliberately no host route to 10.99.0.1 on v0: the client must obtain its
# lease over AF_PACKET with no route back to the server (rp_filter proof).
ROUTER6=$(nsenter -t "$PEER_NS_PID" -n ip -6 addr show dev v1 |
    awk '/inet6 fe80:/{print $2}' | cut -d/ -f1 | head -n1)
[ -n "$ROUTER6" ] || fail "peer has no link-local IPv6 address"

mkdir -p "$WORK/root/data/system/etc/network"
mkdir -p "$WORK/root/run/network"
# Test-only peer: DHCP server and DNS on v1, bound inside the peer namespace.
nsenter -t "$PEER_NS_PID" -n python3 "$TESTS/fake_net_peer.py" v1 10.99.0.1 60 "$PEER_LOG" &
PEER_PID=$!
wait_for "peer ready" "$PEER_LOG" 10 || fail "fake peer did not start"

# ---- resolved without upstream: SERVFAIL -------------------------------
"$RESOLVED" --root "$WORK/root" --listen 127.0.0.1:5353 >"$WORK/res.log" 2>&1 &
RES_PID=$!
wait_for "listening" "$WORK/res.log" 5 || fail "resolved did not listen"
out=$(python3 "$TESTS/dns_query.py" 127.0.0.1 5353 example.test) ||
    fail "query with no upstream got no answer: $out"
echo "$out" | grep -F "rcode=2" >/dev/null || fail "expected SERVFAIL without upstream: $out"

# ---- DHCP acquisition (no rp_filter workaround) -------------------------
# Pin the client to v0. "auto" would also consider v1, which is the peer's own
# side of the pair in this namespace, so the client and server would collide.
cat > "$WORK/root/data/system/etc/network/netd.conf" <<'EOF'
interface = v0
method = dhcp
EOF
start_netd
wait_for "lease 60 s" "$NETD_LOG" 20 || fail "DHCP did not complete"
eventually 5 has_addr 10.99.0.50 || fail "address 10.99.0.50 not configured"
eventually 5 has_default "via 10.99.0.1" || fail "default route via 10.99.0.1 missing"
echo "ok: DHCP lease bound without any route to the server (AF_PACKET)"

# ---- SLAAC IPv6 ---------------------------------------------------------
# iproute2 prints the SLAAC address with an explicit zero group
# (2001:db8:1:0:...), so match that form.
eventually 15 has_addr6 "2001:db8:1:" || fail "SLAAC address in 2001:db8:1::/64 missing"
eventually 5 has_default6 "$ROUTER6" || fail "IPv6 default route via $ROUTER6 missing"
grep -F "nameserver 2001:db8:1::53" "$WORK/root/run/network/upstream-dns.conf" >/dev/null ||
    fail "RDNSS server 2001:db8:1::53 not published"
grep -F "nameserver 10.99.0.1" "$WORK/root/run/network/upstream-dns.conf" >/dev/null ||
    fail "upstream DNS not published"
echo "ok: SLAAC address, IPv6 default route and RDNSS published"

# ---- DNS forwarding through resolved -----------------------------------
out=$(python3 "$TESTS/dns_query.py" 127.0.0.1 5353 example.test) ||
    fail "forwarded query failed: $out"
echo "$out" | grep -F "rcode=0" >/dev/null || fail "forwarded query not NOERROR: $out"
echo "ok: DNS forwarded through uinit-resolved"

# The resolved service reads upstream changes without restart; the query above
# already proves the upstream path. Check that netd really queried the peer.
wait_for "DNS query" "$PEER_LOG" 2 || fail "peer saw no DNS query"

# ---- resolv.conf publishing ---------------------------------------------
grep -F "nameserver 127.0.0.53" "$WORK/root/etc/resolv.conf" >/dev/null ||
    fail "resolv.conf does not point at the loopback resolver"
grep -F "nameserver 10.99.0.1" "$WORK/root/etc/resolv.conf" >/dev/null ||
    fail "resolv.conf missing upstream fallback"
echo "ok: resolv.conf published with loopback stub first"

# ---- response cache ------------------------------------------------------
# The peer answers A queries with a real record (TTL 300), so a second
# identical query must be served from the resolver cache without the peer
# seeing another query for that name.
before=$(grep -c "DNS query" "$PEER_LOG" || true)
out=$(python3 "$TESTS/dns_query.py" 127.0.0.1 5353 cache.test) ||
    fail "cache priming query failed: $out"
echo "$out" | grep -F "rcode=0" >/dev/null || fail "cache priming query not NOERROR: $out"
mid=$(grep -c "DNS query" "$PEER_LOG" || true)
[ "$mid" -gt "$before" ] || fail "peer did not see the cache priming query"
out=$(python3 "$TESTS/dns_query.py" 127.0.0.1 5353 cache.test) ||
    fail "cached query failed: $out"
echo "$out" | grep -F "rcode=0" >/dev/null || fail "cached query not NOERROR: $out"
sleep 0.3
after=$(grep -c "DNS query" "$PEER_LOG" || true)
[ "$after" = "$mid" ] ||
    fail "second query reached the peer instead of the cache ($before/$mid/$after)"
echo "ok: second identical query served from cache"

# ---- pinned DNS with DHCP --------------------------------------------------
# Explicit dns = entries override the servers learned from DHCP/RDNSS, and
# config search domains are published. The peer itself serves DNS, so
# forwarding keeps working with the pinned server.
stop_netd
cat > "$WORK/root/data/system/etc/network/netd.conf" <<'EOF'
interface = v0
method = dhcp
dns = 10.99.0.1
search = pinned.test
EOF
start_netd
wait_for "lease 60 s" "$NETD_LOG" 20 || fail "DHCP with pinned DNS did not complete"
eventually 10 grep -F "nameserver 10.99.0.1" "$WORK/root/run/network/upstream-dns.conf" >/dev/null ||
    fail "pinned DNS not published"
if grep -F "2001:db8:1::53" "$WORK/root/run/network/upstream-dns.conf" >/dev/null; then
    fail "RDNSS still published despite pinned DNS"
fi
grep -F "search pinned.test" "$WORK/root/etc/resolv.conf" >/dev/null ||
    fail "config search domain not published in resolv.conf"
out=$(python3 "$TESTS/dns_query.py" 127.0.0.1 5353 pinned.test) ||
    fail "query with pinned DNS failed: $out"
echo "$out" | grep -F "rcode=0" >/dev/null || fail "query with pinned DNS not NOERROR: $out"
echo "ok: pinned dns = overrides learned DNS; config search published"

# ---- lease renewal (T1 = lease/2 = 30 s) -------------------------------
wait_for "DHCP REQUEST renew 10.99.0.50" "$PEER_LOG" 45 ||
    fail "lease was not renewed at T1"
eventually 5 has_addr 10.99.0.50 || fail "address lost after renewal"
echo "ok: lease renewed at T1"

# ---- carrier loss and recovery ----------------------------------------
nsenter -t "$PEER_NS_PID" -n ip link set v1 down
wait_for "carrier lost on v0" "$NETD_LOG" 10 || fail "carrier loss not detected"
eventually 5 no_addr || fail "address not withdrawn on carrier loss"
eventually 5 no_global6 || fail "SLAAC address not withdrawn on carrier loss"
eventually 5 no_default6 || fail "IPv6 default route not withdrawn on carrier loss"
nsenter -t "$PEER_NS_PID" -n ip link set v1 up
wait_for "DHCP REQUEST select 10.99.0.50" "$PEER_LOG" 30 ||
    fail "DHCP did not restart after carrier returned"
eventually 15 has_addr 10.99.0.50 || fail "address not restored after carrier returned"
eventually 15 has_addr6 "2001:db8:1:" || fail "SLAAC address not restored after carrier returned"
echo "ok: carrier loss withdraws and recovery re-acquires"

# ---- clean shutdown withdraws configuration ---------------------------
stop_netd
eventually 5 no_addr || fail "address left behind after SIGTERM"
eventually 5 no_default || fail "default route left behind after SIGTERM"
eventually 5 no_global6 || fail "SLAAC address left behind after SIGTERM"
eventually 5 no_default6 || fail "IPv6 default route left behind after SIGTERM"
[ ! -e "$WORK/root/run/network/upstream-dns.conf" ] ||
    fail "upstream DNS left behind after SIGTERM"
[ ! -e "$WORK/root/etc/resolv.conf" ] ||
    fail "resolv.conf left behind after SIGTERM"
echo "ok: SIGTERM withdraws address, route and DNS"

# ---- static IPv4 + static IPv6 ------------------------------------------
cat > "$WORK/root/data/system/etc/network/netd.conf" <<'EOF'
interface = v0
method = static
address = 10.99.0.60/24
gateway = 10.99.0.1
address6 = 2001:db8:1::60/64
gateway6 = fe80::1
dns = 10.99.0.1
dns = 2001:db8:1::53
EOF
start_netd
wait_for "10.99.0.60/24 via 10.99.0.1" "$NETD_LOG" 10 ||
    fail "static configuration not applied"
eventually 5 has_addr 10.99.0.60 || fail "static address missing"
eventually 5 has_default "via 10.99.0.1" || fail "static default route missing"
eventually 5 has_addr6 "2001:db8:1::60" || fail "static IPv6 address missing"
eventually 5 has_default6 "fe80::1" || fail "static IPv6 default route missing"
grep -F "nameserver 2001:db8:1::53" "$WORK/root/run/network/upstream-dns.conf" >/dev/null ||
    fail "static IPv6 DNS not published"
stop_netd
eventually 5 no_addr || fail "static address left behind"
eventually 5 no_global6 || fail "static IPv6 address left behind"
echo "ok: static dual-stack configuration applied and withdrawn"

# ---- ipv6 = off installs no SLAAC configuration -------------------------
cat > "$WORK/root/data/system/etc/network/netd.conf" <<'EOF'
interface = v0
method = dhcp
ipv6 = off
EOF
start_netd
wait_for "lease 60 s" "$NETD_LOG" 20 || fail "DHCP (ipv6=off) did not complete"
sleep 3
no_global6 || fail "SLAAC address appeared with ipv6 = off"
no_default6 || fail "IPv6 default route appeared with ipv6 = off"
stop_netd
echo "ok: ipv6 = off suppresses SLAAC"

kill "$RES_PID" 2>/dev/null || true
wait "$RES_PID" 2>/dev/null || true
RES_PID=

echo "network e2e tests passed"
