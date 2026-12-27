# Uinit network stack

The `network/` component provides two foreground services that Uinit starts
and supervises. They bring up dual-stack (IPv4 + IPv6) connectivity over a
wired Ethernet link and forward DNS queries.

- `uinit-netd` selects an Ethernet link, waits for carrier, and configures
  it. IPv4 comes from DHCPv4 or static settings; IPv6 comes from SLAAC
  (Router Advertisements with RDNSS) or static settings. It installs the
  addresses and default routes, and publishes the upstream DNS servers.
- `uinit-resolved` is a loopback DNS forwarder. It listens on
  `127.0.0.53:53` by default and relays each query to the upstream servers
  that `uinit-netd` published (IPv4 or IPv6).

Scope of this release: dual-stack, one active link at a time, Ethernet
only. Wireless, DHCPv6, DNSSEC, TCP DNS, DNS caching, and resolv.conf
management are not implemented.

## Build and test

From the repository root:

```sh
make network
make -C network test
```

`make -C network test` runs three suites:

| Suite | What it checks | Host impact |
| --- | --- | --- |
| `test_units.sh` | Option parsing, config parsing, rejected configs | None (`--check` only) |
| `test_e2e.sh` | DHCPv4, SLAAC, DNS forwarding, renewal, carrier loss, SIGTERM cleanup, static dual-stack, `ipv6 = off` | None (runs in a private `unshare -rn` namespace) |

`test_e2e.sh` skips with status 0 when unprivileged network namespaces are
not available. It never touches the host's interfaces, routes, or files
outside a temporary directory. In particular, the test adds **no** host
route to the DHCP server: DHCP must complete with no route back to the
server, which proves the AF_PACKET receive path (see below).

The binaries are written to `network/build/`. `make install PREFIX=/urados`
installs them into `/urados/bin/` (or use `DESTDIR` when staging an image).

## Configuration: `netd.conf`

`uinit-netd` reads `/urados/etc/urados/network/netd.conf`. If the file is
absent, it uses DHCPv4 + SLAAC on an automatically selected link. The
format is one `key = value` per line, with `#` comments:

```text
interface = auto          # "auto" or a link name such as eth0
method = dhcp             # "dhcp" or "static"
ipv6 = auto               # "auto", "off", "slaac" or "static" (see below)
dhcp_timeout = 10         # seconds per DHCP attempt (1..120)

# Only with method = static:
address = 192.0.2.10/24   # required (IPv4)
gateway = 192.0.2.1       # optional; omit for an on-link-only network
address6 = 2001:db8::10/64  # optional (IPv6)
gateway6 = fe80::1        # optional (IPv6), "%scope" allowed
dns = 192.0.2.53          # required, repeatable, up to 4, either family
dns = 2001:db8::53        #   ("%scope" allowed for link-local IPv6)
```

Rules enforced at load time:

- `address`, `gateway`, `address6`, `gateway6`, and `dns` require
  `method = static`.
- `method = static` requires `address` and at least one `dns`.
- Unknown keys are errors. Each error is reported with its line number.

### IPv6 acquisition (`ipv6 =`)

| Value | `method = dhcp` | `method = static` |
| --- | --- | --- |
| `auto` (default) | SLAAC | Static if `address6` is given, otherwise off |
| `off` | Off | Off |
| `slaac` | SLAAC | SLAAC (plus the static IPv4 configuration) |
| `static` | Error (`address6` requires static) | Static `address6`/`gateway6`; error if `address6` is missing |

SLAAC uses Router Advertisements received on an `AF_PACKET` socket (no
kernel IPv6 address needs to exist first). `uinit-netd` sets
`accept_ra=0` on the managed link so the kernel does not install its own
SLAAC configuration alongside the managed one. One router is tracked at a
time; from its advertisements `uinit-netd` derives one SLAAC address
(first autonomous prefix with a usable preferred lifetime, combined with
the link MAC via modified EUI-64), the default route, and any RDNSS DNS
servers. When the preferred lifetime or router lifetime lapses, the IPv6
configuration is withdrawn.

Validate a file without touching the network:

```sh
uinit-netd --root /path/to/root --check
```

`--root DIR` moves all paths (configuration, runtime state) below `DIR`.
Use it for staging. It is not a security boundary. (The `accept_ra`
sysctl is always written in the real `/proc` tree, since it describes the
link itself, not staged state.)

## Link selection and lifecycle

With `interface = auto`, `uinit-netd` chooses the first link that is
Ethernet (`ARPHRD_ETHER`), has a 6-byte MAC address, and is not `lo`. A
named interface must be Ethernet, or the daemon refuses it. The daemon
then:

1. Brings the link administratively up.
2. Waits for carrier (`LOWER_UP`), polling about once per second.
3. Acquires configuration (DHCPv4 exchange and/or SLAAC, or the static
   values).
4. Installs the addresses, default routes, and publishes the DNS list to
   `run/network/upstream-dns.conf` (written atomically, one
   `nameserver ADDR` line per server; link-local IPv6 servers carry a
   `%scope` suffix naming the link).
5. For DHCPv4, renews at T1 (half the lease, minimum 60 s). Renewal is
   unicast to the server. If the server returns a different address, the
   daemon reapplies the configuration. If the lease expires without a
   renewal, the daemon restarts DHCP. SLAAC configuration is refreshed
   from Router Advertisements and withdrawn when lifetimes lapse.
6. On carrier loss or link removal, it withdraws the configuration and
   waits for carrier to return.
7. On `SIGTERM`, `SIGINT`, or `SIGHUP`, it withdraws the addresses,
   routes, and DNS list, then exits 0.

If acquisition fails, the daemon logs the error and retries every 5
seconds. A failed attempt does not stop the daemon.

The DHCPv4 client transmits from a UDP socket pinned to the link with
`SO_BINDTODEVICE` and implements DISCOVER, OFFER, REQUEST, ACK, and
unicast renewal. Transaction IDs come from `getrandom(2)`. It does not
implement DECLINE, INFORM, rebinding, or ARP conflict detection.

### Reverse-path filtering

DHCP replies are received on an `AF_PACKET` socket bound to the link
(`ETH_P_IP`, ports 67→68, matched on transaction ID and client MAC), not
on the UDP socket. The kernel delivers packet-socket frames before the
IPv4 reverse-path filter runs, so strict filtering (`rp_filter=2`) can no
longer drop an OFFER from a server on the link before the client has an
address — the failure mode that previously required a manual host route.
Where `AF_PACKET` is unavailable the client falls back to receiving on
the UDP socket.

## Runtime state

| Path (below `--root`) | Written by | Contents |
| --- | --- | --- |
| `run/network/upstream-dns.conf` | `uinit-netd` | `nameserver ADDR` lines for the current configuration |

The file is removed on startup (a previous run's DNS list must not
outlive its configuration) and on withdrawal.

## DNS forwarding: `uinit-resolved`

```sh
uinit-resolved [--root DIR] [--listen ADDR[:PORT]] [--check] [-v]
```

- Default listen address: `127.0.0.53:53`. Binding port 53 requires root
  or `CAP_NET_BIND_SERVICE`. IPv6 listen addresses are accepted as
  `ADDR`, `ADDR:PORT` (single colon, IPv4 only), or `[ADDR]:PORT`.
- The upstream list is re-read for every query, so a change made by
  `uinit-netd` takes effect without restarting `uinit-resolved`. Upstreams
  may be IPv4 or IPv6; link-local IPv6 upstreams are reached through the
  interface named in their `%scope` suffix.
- Each query is sent to the upstream servers in order. A server that does
  not answer within 2 seconds is skipped. The first reply whose
  transaction ID matches and whose QR bit is set is returned to the
  client.
- When no upstream answers, or none is configured, the client receives a
  `SERVFAIL` that echoes its question.
- Queries are handled one at a time. The service is UDP only and has no
  cache.

## Uinit integration

The tracked example imports `units/network.uinit`, which optionally spawns
both daemons:

```text
optional spawn -- /urados/bin/uinit-netd
optional spawn -- /urados/bin/uinit-resolved
```

Optional startup means that a missing binary or a configuration error does
not stop the rest of the boot. Uinit does not restart either daemon. A
production image should add a supervisor or restart policy if it needs
connectivity to recover from a crash.

The example boot tree does not configure a real interface. Deploy a
`netd.conf` that matches the target device before relying on these
services.

## Known limitations

- Only the first Ethernet link is used with `interface = auto`.
- No DHCPv6 (stateful IPv6 addressing), wireless, DNSSEC, TCP DNS, or DNS
  caching. SLAAC addresses use modified EUI-64 interface identifiers;
  stable-privacy addresses (RFC 7217) are not implemented.
- `uinit-resolved` handles one query at a time and has no cache.

## Privilege model

Both daemons need `CAP_NET_ADMIN` to change links, addresses, and routes,
and `CAP_NET_BIND_SERVICE` to bind DNS port 53 (`uinit-resolved` only).
DHCP uses port 68, which also needs `CAP_NET_BIND_SERVICE`, and the
`AF_PACKET` sockets need `CAP_NET_RAW`. They run as root under Uinit
today. Dropping to a dedicated service account with those capabilities is
a follow-up.
