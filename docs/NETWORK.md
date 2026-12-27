# Uinit network stack

The `network/` component provides two foreground services that Uinit starts
and supervises. They bring up basic IPv4 connectivity over a wired Ethernet
link and forward DNS queries.

- `uinit-netd` selects an Ethernet link, waits for carrier, and configures it
  with either DHCPv4 or a static address. It installs the address and default
  route, and publishes the upstream DNS servers.
- `uinit-resolved` is a loopback DNS forwarder. It listens on `127.0.0.53:53`
  by default and relays each query to the upstream servers that `uinit-netd`
  published.

Scope of this release: IPv4, one active link at a time, Ethernet only. Wireless,
IPv6, DNSSEC, TCP DNS, DNS caching, and resolv.conf management are not
implemented.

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
| `test_e2e.sh` | DHCP, DNS forwarding, renewal, carrier loss, SIGTERM cleanup, static mode | None (runs in a private `unshare -rn` namespace) |

`test_e2e.sh` skips with status 0 when unprivileged network namespaces are not
available. It never touches the host's interfaces, routes, or files outside a
temporary directory.

The binaries are written to `network/build/`. `make install PREFIX=/urados`
installs them into `/urados/bin/` (or use `DESTDIR` when staging an image).

## Configuration: `netd.conf`

`uinit-netd` reads `/urados/etc/urados/network/netd.conf`. If the file is
absent, it uses DHCP on an automatically selected link. The format is one
`key = value` per line, with `#` comments:

```text
interface = auto          # "auto" or a link name such as eth0
method = dhcp             # "dhcp" or "static"
dhcp_timeout = 10         # seconds per DHCP attempt (1..120)

# Only with method = static:
address = 192.0.2.10/24   # required
gateway = 192.0.2.1       # optional; omit for an on-link-only network
dns = 192.0.2.53          # required, repeatable, up to 4
```

Rules enforced at load time:

- `address`, `gateway`, and `dns` require `method = static`.
- `method = static` requires `address` and at least one `dns`.
- Unknown keys are errors. Each error is reported with its line number.

Validate a file without touching the network:

```sh
uinit-netd --root /path/to/root --check
```

`--root DIR` moves all paths (configuration, runtime state) below `DIR`. Use
it for staging. It is not a security boundary.

## Link selection and lifecycle

With `interface = auto`, `uinit-netd` chooses the first link that is Ethernet
(`ARPHRD_ETHER`), has a 6-byte MAC address, and is not `lo`. A named interface
must be Ethernet, or the daemon refuses it. The daemon then:

1. Brings the link administratively up.
2. Waits for carrier (`LOWER_UP`), polling about once per second.
3. Acquires configuration (DHCP exchange, or the static values).
4. Installs the address (`ip addr` equivalent), default route, and publishes
   the DNS list to `run/network/upstream-dns.conf` (written atomically).
5. For DHCP, renews at T1 (half the lease, minimum 60 s). Renewal is unicast
   to the server. If the server returns a different address, the daemon
   reapplies the configuration. If the lease expires without a renewal, the
   daemon restarts DHCP.
6. On carrier loss or link removal, it withdraws the configuration and waits
   for carrier to return.
7. On `SIGTERM`, `SIGINT`, or `SIGHUP`, it withdraws the address, route, and
   DNS list, then exits 0.

If acquisition fails, the daemon logs the error and retries every 5 seconds. A
failed attempt does not stop the daemon.

The DHCP client binds `0.0.0.0:68` to the link with `SO_BINDTODEVICE` and
implements DISCOVER, OFFER, REQUEST, ACK, and unicast renewal. Transaction IDs
come from `getrandom(2)`. It does not implement DECLINE, INFORM, rebinding, or
ARP conflict detection.

## Runtime state

| Path (below `--root`) | Written by | Contents |
| --- | --- | --- |
| `run/network/upstream-dns.conf` | `uinit-netd` | `nameserver ADDR` lines for the current configuration |

The file is removed on startup (a previous run's DNS list must not outlive its
configuration) and on withdrawal.

## DNS forwarding: `uinit-resolved`

```sh
uinit-resolved [--root DIR] [--listen ADDR[:PORT]] [--check] [-v]
```

- Default listen address: `127.0.0.53:53`. Binding port 53 requires root or
  `CAP_NET_BIND_SERVICE`.
- The upstream list is re-read for every query, so a change made by
  `uinit-netd` takes effect without restarting `uinit-resolved`.
- Each query is sent to the upstream servers in order. A server that does not
  answer within 2 seconds is skipped. The first reply whose transaction ID
  matches and whose QR bit is set is returned to the client.
- When no upstream answers, or none is configured, the client receives a
  `SERVFAIL` that echoes its question.
- Queries are handled one at a time. The service is UDP only and has no cache.

## Uinit integration

The tracked example imports `units/network.uinit`, which optionally spawns both
daemons:

```text
optional spawn -- /urados/bin/uinit-netd
optional spawn -- /urados/bin/uinit-resolved
```

Optional startup means that a missing binary or a configuration error does
not stop the rest of the boot. Uinit does not restart either daemon. A
production image should add a supervisor or restart policy if it needs
connectivity to recover from a crash.

The example boot tree does not configure a real interface. Deploy a
`netd.conf` that matches the target device before relying on these services.

## Known limitations

- **Reverse-path filtering.** The DHCP client receives replies on a UDP socket.
  With strict reverse-path filtering (`rp_filter=2`), the kernel can drop an
  OFFER from a server on the link before the client has an address, because no
  route back to the server exists yet. The end-to-end test works around this
  with a host route on the client side. A follow-up should receive DHCP on an
  `AF_PACKET` socket, as `dhclient` does, which avoids the check. Until then,
  deployments on hosts with `rp_filter=2` should verify DHCP on the target.
- Only the first Ethernet link is used with `interface = auto`.
- No IPv6, wireless, DNSSEC, TCP DNS, or DNS caching.

## Privilege model

Both daemons need `CAP_NET_ADMIN` to change links, addresses, and routes, and
`CAP_NET_BIND_SERVICE` to bind DNS port 53 (`uinit-resolved` only). DHCP uses
port 68, which also needs `CAP_NET_BIND_SERVICE`. They run as root under Uinit
today. Dropping to a dedicated service account with those capabilities is a
follow-up.
