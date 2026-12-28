# Wireless support: uinit-wirelessd

`uinit-wirelessd` brings up a Wi-Fi station link: it starts the system
`wpa_supplicant`, configures it from Urados-owned configuration, watches
association state over the supplicant's control interface, and publishes
the result for `uinit-netd` and operators. `uinit-netd` then treats the
wireless interface like any other Ethernet link — DHCPv4/SLAAC, routes, and
DNS publication are unchanged.

Scope of this release: infrastructure (managed) station mode on a single
wireless interface, WPA/WPA2/WPA3-Personal, open networks, legacy WEP, and
WPA-Enterprise (802.1X/EAP via `phase1`/`phase2` passthrough). AP mode,
hostapd, Wi-Fi Direct/P2P, WPS enrollment, and roaming certificates/smart
cards are out of scope (use `wpa_cli`/`wpa_gui` with the same supplicant
when needed).

## Architecture and license boundary

Wirelessd deliberately does **not** reimplement IEEE 802.11 association,
the 4-way handshake, or EAP, and it does not link `wpa_supplicant` code.
Instead:

1. `uinit-wirelessd` spawns the system `wpa_supplicant` binary as a child
   process (separate package, BSD-3-Clause upstream).
2. It talks to the supplicant over a Unix datagram control socket using
   the vendored BSD-3-Clause `wpa_ctrl` client (`network/vendor/hostap/`),
   the same client library `wpa_cli` uses. No supplicant, EAP, or TLS code
   is linked into Urados binaries.
3. `nl80211` scanning, when wanted outside the supplicant, lives in the
   separate `uinit-wlan-scan` helper — the only binary that links libnl
   (LGPL-2.1), always dynamically. Wirelessd itself never links libnl; it
   discovers the wireless interface via `/sys/class/net/*/phy80211`.

The full rationale, component table, and verification commands (`ldd`,
static-link refusal) are in
[`network/THIRD-PARTY-LICENSES.md`](../network/THIRD-PARTY-LICENSES.md).
In short: Urados stays Apache-2.0 (BSD/proprietary usable), the vendored
client is BSD-3-Clause with notices shipped, `wpa_supplicant` stays an
external process, and libnl stays a dynamic dependency of one optional
helper.

## Build and test

From the repository root:

```sh
make network
make -C network test
```

`make -C network test` runs the wired suites plus the wireless suites:

| Suite | What it checks | Host impact |
| --- | --- | --- |
| `test_units.sh` | netd/resolved options and `netd.conf` parsing | None (`--check` only) |
| `test_wireless_units.sh` | wirelessd/scan options, `wirelessd.conf` parsing, secret non-leakage in `--check` | None (`--check` only) |
| `test_wireless_e2e.sh` | Daemon lifecycle against a fake supplicant (`tests/fake_supplicant.py`) speaking the real control protocol: generated config mode, STATUS, state publishing, clean SIGTERM | None (temp `--root`; no hardware needed) |
| `test_e2e.sh` | DHCPv4/SLAAC/DNS in a private namespace | None |

Build variants:

```sh
make -C network WITHOUT_LIBNL_SCAN=1   # omit uinit-wlan-scan (no libnl needed)
make -C network STATIC_LIBNL=1         # refused: libnl must stay dynamic
```

The scan helper additionally needs the libnl development package
(`libnl-3-dev` / `libnl-devel`); wirelessd and netd need only a C11
compiler and Linux UAPI headers.

## Configuration: `wirelessd.conf`

`uinit-wirelessd` reads `/data/system/etc/network/wirelessd.conf` (below
`--root` when staged). If the file is absent it uses defaults with no
configured networks (the supplicant starts scan-capable but associates
nowhere). The format mirrors `netd.conf`: one `key = value` per line with
`#` comments, plus wpa-style `network { ... }` blocks:

```text
interface = auto              # "auto" or a name such as wlan0
supplicant = /usr/sbin/wpa_supplicant   # optional; PATH search if omitted
connect_timeout = 30          # seconds (5..180) to wait for association before reassociating
scan_mode = on-demand         # "on-demand" or "periodic"
scan_interval = 60            # seconds between scans when periodic (10..3600)
autoreconnect = yes           # REASSOCIATE after disconnect (default yes)

network {
    ssid = "HomeNet"
    psk = "correct horse battery staple"
    priority = 10
}

network {
    ssid = "Cafe_Guest"
    keymgmt = NONE            # open network
}

network {
    ssid = "CorpNet"
    keymgmt = WPA-EAP
    identity = "user@example.com"
    password = "..."
    phase1 = "peapver=0"
    phase2 = "auth=MSCHAPV2"
}
```

Network keys: `ssid` (required, 1..32 octets), `psk` (8..63-char passphrase
or 64-hex raw PSK), `keymgmt` (`WPA-PSK` default, `NONE`, `WEP`,
`WPA-EAP`), `bssid` (pin to one AP), `wep_key0`/`wep_tx_idx` (WEP),
`identity`/`password`/`phase1`/`phase2` (EAP), `priority` (higher wins),
`scan_ssid` (hidden-SSID probing), `disabled`. At most 8 networks.
Unknown keys are errors reported with a line number, exactly as in
`netd.conf`.

On every start, wirelessd renders these profiles into
`run/network/wpa_supplicant.conf` (mode `0600`, atomic write) and points
the supplicant at it. Never edit the generated file; change
`wirelessd.conf` and restart wirelessd. `--check` validates the file and
prints the profiles **without secrets** (PSKs and EAP passwords are never
printed).

Validate without touching the network:

```sh
uinit-wirelessd --root /path/to/root --check
```

## Lifecycle

1. Wirelessd picks the interface (`interface =`, or the first
   `/sys/class/net` entry with a `phy80211`/`wireless` marker when
   `auto`), renders `wpa_supplicant.conf`, and spawns
   `wpa_supplicant -i <if> -c <conf> -C <ctrl_dir> -D nl80211`.
2. It opens two control connections: one for commands (`STATUS`, `SCAN`,
   `REASSOCIATE`, `SIGNAL_POLL`) and one `ATTACH`ed monitor for
   `CTRL-EVENT-CONNECTED`/`DISCONNECTED`/`TERMINATING`.
3. While disconnected with `scan_mode = periodic`, it issues `SCAN` every
   `scan_interval` seconds so the supplicant can roam to a configured
   network. With `autoreconnect = yes` it issues `REASSOCIATE` after a
   disconnect.
4. On association it publishes `run/network/wireless-state.conf` (see
   below) and refreshes it every few seconds (RSSI, frequency).
5. If the supplicant exits, wirelessd restarts it with exponential backoff
   (1 s doubling to 30 s).
6. On `SIGTERM`/`SIGINT`/`SIGHUP` it detaches, terminates the supplicant,
   removes the state file, and exits 0.

## Runtime state

| Path (below `--root`) | Written by | Contents |
| --- | --- | --- |
| `run/network/wpa_supplicant.conf` | `uinit-wirelessd` | Generated supplicant config (mode 0600); contains PSKs/passwords |
| `run/network/wireless-state.conf` | `uinit-wirelessd` | `interface=`, `connected=yes/no`, and when associated `ssid=`, `bssid=`, `frequency=`, `signal_dbm=`, `updated_ms=` |
| `run/network/wpa_ctrl/<ifname>` | `wpa_supplicant` | Control sockets (commands + event monitors); also usable by `wpa_cli -p <ctrl_dir>` |

`wireless-state.conf` is removed on startup and on shutdown so stale
association state never outlives the daemon.

## Scanning: `uinit-wlan-scan`

```sh
uinit-wlan-scan [--interface IFNAME] [--help] [--version]
```

Lists nearby BSSs via nl80211, one per line, tab-separated:
`SSID, BSSID, signal dBm, frequency MHz, encrypted, flags`. Hidden SSIDs
print with an empty SSID field. The helper triggers a scan, waits briefly,
and dumps results. It is optional: omit it with `WITHOUT_LIBNL_SCAN=1`, or
use `wpa_cli -p run/network/wpa_ctrl scan_results` against the running
supplicant instead. This helper is the sole libnl consumer and always
links it dynamically (see the license boundary above).

## Handoff to uinit-netd

Today the wired flow is unchanged: point `netd.conf` at the wireless
interface name and netd configures DHCP/SLAAC on it once carrier appears
(association brings carrier up):

```text
# netd.conf
interface = wlan0
method = dhcp
```

Wirelessd only owns association; netd owns addresses, routes, and DNS.
Ordering in the Uinit unit (below) starts wirelessd first so association
can begin while the rest of boot proceeds; netd simply waits for carrier
on `wlan0`. A future release may have netd consume
`wireless-state.conf` directly (e.g. to prefer wired over wireless, or to
delay DHCP until `connected=yes`); the state file format is the stable
contract for that.

## Uinit integration

The tracked example `units/network.uinit` optionally spawns wirelessd
alongside netd and resolved:

```text
optional spawn -- /urados/bin/uinit-wirelessd
optional spawn -- /urados/bin/uinit-netd
optional spawn -- /urados/bin/uinit-resolved
```

Optional startup means a missing supplicant binary, missing hardware, or a
configuration error does not stop boot. Deploy a `wirelessd.conf` matching
the target device (interface name, networks) and install `wpa_supplicant`
in the image; without a supplicant binary wirelessd logs and retries with
backoff.

## Privilege model

Wirelessd needs `CAP_NET_ADMIN` (interface up, `nl80211` operations via the
supplicant) and write access to the `--root` runtime tree. The supplicant
child inherits wirelessd's privileges; on a production image, run both
under a dedicated service account with only the needed capabilities, and
keep `run/network/wpa_supplicant.conf` at mode `0600` (wirelessd enforces
this). The control-socket directory should be group-restricted on a
multi-user system so unprivileged users cannot drive the supplicant.

## Known limitations

- One wireless interface, station mode only. No AP/hostapd mode (run the
  system `hostapd` separately if needed; it is likewise BSD-3-Clause
  upstream and external).
- No WPS enrollment, P2P/Wi-Fi Direct, or EAP-TLS smart-card flows beyond
  `phase1`/`phase2` string passthrough. Use `wpa_cli`/`wpa_gui` for those.
- Enterprise certificate validation depends on the strings supplied in
  `phase1` (e.g. `tls_ca_cert=...`); wirelessd does not manage certificates.
- Association completion is event-driven (`CTRL-EVENT-CONNECTED`); if it
  does not happen within `connect_timeout` seconds while networks are
  configured, wirelessd logs it and re-issues `REASSOCIATE` (when
  `autoreconnect = yes`). The supplicant remains authoritative for each
  individual attempt.
- Scanning via `uinit-wlan-scan` needs libnl at runtime; builds without it
  still associate normally.

## Testing with real hardware

1. Install `wpa_supplicant` and build with `make network`.
2. Write `/data/system/etc/network/wirelessd.conf` for your AP (see above)
   and point `netd.conf` at the wireless interface.
3. Run `uinit-wirelessd --root / --check`, then start wirelessd and watch
   for `associated` in its log and `connected=yes` in
   `run/network/wireless-state.conf`.
4. Confirm netd binds a lease on the wireless interface and DNS resolves.
5. `uinit-wlan-scan` should list neighbouring BSSs; `wpa_cli -p
   run/network/wpa_ctrl status` should agree with the state file.
