# Uinit network stack

The `network/` component provides foreground services that Uinit starts
and supervises. They bring up dual-stack (IPv4 + IPv6) connectivity over a
wired Ethernet or wireless link and forward DNS queries.

- `uinit-netd` selects a link, waits for carrier, and configures it.
  IPv4 comes from DHCPv4 or static settings; IPv6 comes from SLAAC
  (Router Advertisements with RDNSS) or static settings. It installs the
  addresses and default routes, and publishes the upstream DNS servers.
- `uinit-wirelessd` owns wireless association through an embedded hostap
  station engine for WPA/WPA2-Personal and open networks; WEP and WPA-EAP are
  rejected. It publishes association state without requiring an external
  `wpa_supplicant` executable. See [the wireless guide](WIRELESS.md). Netd
  then configures the wireless interface exactly like a wired one.
- `uinit-resolved` is a loopback DNS forwarder. It listens on
  `127.0.0.53:53` by default and relays each query to the upstream servers
  that `uinit-netd` published (IPv4 or IPv6).

Scope of this release: dual-stack, one active link at a time. Wired Ethernet
is handled by `uinit-netd` directly; wireless station association is handled
in-process by `uinit-wirelessd` (see [WIRELESS.md](WIRELESS.md) for its
supported security modes, dynamic library dependencies, and upstream notices).
DHCPv6 is not implemented.

## Build and test

From the repository root:

```sh
make network
make -C network test
```

`make -C network test` runs four suites:

| Suite | What it checks | Host impact |
| --- | --- | --- |
| `test_units.sh` | Option parsing, config parsing, rejected configs | None (`--check` only) |
| `test_wireless_units.sh` | Wireless option/config parsing, supported and rejected security modes | None (`--check` only) |
| `test_wireless_e2e.sh` | Hostap parses the generated SSID/PSK profile, then exercises startup/shutdown without Wi-Fi hardware or an external supplicant | None (temporary `--root`) |
| `test_e2e.sh` | DHCPv4, SLAAC, DNS forwarding, renewal, carrier loss, SIGTERM cleanup, static dual-stack, `ipv6 = off` | None (runs in a private `unshare -rn` namespace) |

`test_e2e.sh` skips with status 0 when unprivileged network namespaces are
not available. It never touches the host's interfaces, routes, or files
outside a temporary directory. In particular, the test adds **no** host
route to the DHCP server: DHCP must complete with no route back to the
server, which proves the AF_PACKET receive path (see below).

The binaries are written to `network/build/`. `make install PREFIX=/urados`
installs them into `/urados/bin/` (or use `DESTDIR` when staging an image).

## Configuration: `netd.conf`

`uinit-netd` reads `/data/system/etc/network/netd.conf`. If the file is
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
dns = 192.0.2.53          # repeatable, up to 4, either family ("%scope"
dns = 2001:db8::53        #   allowed for link-local IPv6); required with
                          #   method = static, optional override with dhcp
```

Rules enforced at load time:

- `address`, `gateway`, `address6`, and `gateway6` require
  `method = static`.
- `method = static` requires `address` and at least one `dns`.
- With `method = dhcp`, explicit `dns =` entries override the DNS
  servers learned from DHCP and Router Advertisements (RDNSS). Without
  them, the learned servers are used.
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
| `etc/resolv.conf` | `uinit-netd` | The loopback stub `127.0.0.53` first, then the current upstreams, plus any search domains |
| `run/network/cache-flush` | `uinit-netd` | Touched on every configuration apply; `uinit-resolved` watches it to drop its cache and validated-zone state |

The files are removed on startup (a previous run's DNS list must not
outlive its configuration) and on withdrawal. `resolv.conf` is a
compatibility fallback for applications that read it directly; the
stub resolver at `127.0.0.53` is the validated path.

## DNS forwarding: `uinit-resolved`

```sh
uinit-resolved [--root DIR] [--listen ADDR[:PORT]] [--check] [-v]
               [--cache-size N | --no-cache]
               [--dnssec=off|opportunistic|validate | --no-dnssec | --validate]
```

- Default listen address: `127.0.0.53:53`. Binding port 53 requires root
  or `CAP_NET_BIND_SERVICE`. IPv6 listen addresses are accepted as
  `ADDR`, `ADDR:PORT` (single colon, IPv4 only), or `[ADDR]:PORT`.
- The upstream list is re-read for every query, so a change made by
  `uinit-netd` takes effect without restarting `uinit-resolved`. Upstreams
  may be IPv4 or IPv6; link-local IPv6 upstreams are reached through the
  interface named in their `%scope` suffix.
- Queries are forwarded upstream over UDP with EDNS0 (advertised size
  1232) and a fresh random transaction ID. A truncated (TC) response is
  retried over TCP. A server that does not answer within 2 seconds is
  skipped (one retry after 700 ms per server). The first usable reply
  is returned to the client, reshaped to the client's EDNS settings:
  the AD bit is set only for validated answers when the client sent
  DO=1, and oversized replies are truncated with TC.
- Responses are cached (default 1024 entries; `--cache-size N` for
  0–8192, `--no-cache` to disable). Positive TTLs are capped at 86400 s
  and negative answers (via the SOA minimum) at 3600 s. The cache is
  flushed when the upstream set changes or when `uinit-netd` touches
  `run/network/cache-flush`.
- DNSSEC validation (default `opportunistic`):
  - `off` — no validation; upstream queries do not set DO.
  - `opportunistic` — validation is attempted; answers that verify get
    the AD bit, cryptographically bogus answers get `SERVFAIL`, and
    answers that cannot be validated (unsigned zone, or data the
    upstream stripped) are served without AD.
  - `validate` — like `opportunistic`, but answers that cannot be
    validated get `SERVFAIL` instead of being served.

  Validation walks the chain from the IANA root trust anchors
  (`network/src/root-anchor.h`) through DS/DNSKEY/RRSIG for each label,
  supporting RSA/SHA-1, RSA/SHA-256, RSA/SHA-512, ECDSA P-256/P-384 and
  Ed25519. Clients that set CD skip validation and never receive AD.
- When no upstream answers, or none is configured, the client receives a
  `SERVFAIL` that echoes its question.
- Queries are handled one at a time.

Search domains come from `netd.conf` (`search = a b`, `domain = x`, up
to six), DHCP options 119/15, and Router Advertisement DNSSL (option
31). They are merged and deduplicated by `uinit-netd` and published in
`resolv.conf`.

## Uinit integration

The tracked example imports `units/network.uinit`, which optionally spawns
all daemons (wireless first, so association can begin during boot; netd
waits for carrier on the wireless interface):

```text
optional spawn -- /urados/bin/uinit-wirelessd
optional spawn -- /urados/bin/uinit-netd
optional spawn -- /urados/bin/uinit-resolved
```

Optional startup means that a missing binary or a configuration error does
not stop the rest of the boot. Uinit does not restart the daemons. A
production image should add a supervisor or restart policy if it needs
connectivity to recover from a crash.

The example boot tree does not configure a real interface. Deploy a
`netd.conf` (and, for wireless, a `wirelessd.conf` plus a system
`wpa_supplicant` binary) that matches the target device before relying on
these services. See [the wireless guide](WIRELESS.md).

## Known limitations

- Only the first Ethernet link is used with `interface = auto`.
- No DHCPv6 (stateful IPv6 addressing). Wireless station mode is handled
  by `uinit-wirelessd`; see [WIRELESS.md](WIRELESS.md) for its limits.
  SLAAC
  addresses use modified EUI-64 interface identifiers;
  stable-privacy addresses (RFC 7217) are not implemented.
- `uinit-resolved` handles one query at a time (no concurrent queries),
  so a slow upstream delays other clients' lookups.
- Negative DNSSEC proofs (NSEC/NSEC3) are not validated: NXDOMAIN and
  NODATA answers are served without AD unless the zone itself is bogus.
- RRSIG records are passed through to clients that did not send DO=1;
  they are not stripped (this can only waste space, and oversized
  replies are still truncated correctly).
- Applications that read `/etc/resolv.conf` directly bypass the
  validating stub when they use the fallback upstream entries.

## Privilege model

Both daemons need `CAP_NET_ADMIN` to change links, addresses, and routes,
and `CAP_NET_BIND_SERVICE` to bind DNS port 53 (`uinit-resolved` only).
DHCP uses port 68, which also needs `CAP_NET_BIND_SERVICE`, and the
`AF_PACKET` sockets need `CAP_NET_RAW`. They run as root under Uinit
today. Dropping to a dedicated service account with those capabilities is
a follow-up.
