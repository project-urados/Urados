# Wireless support: uinit-wirelessd

`uinit-wirelessd` brings up a Wi-Fi station link using a built-in hostap
station engine. It configures the engine from Urados-owned configuration,
watches association state, and publishes the result for `uinit-netd` and
operators. No runtime `wpa_supplicant` executable is required. `uinit-netd`
then treats the wireless interface like any other Ethernet link — DHCPv4/SLAAC,
routes, and DNS publication are unchanged.

Scope of this release: infrastructure (managed) station mode on a single
wireless interface, WPA/WPA2-Personal (PSK), and open networks. WEP and
WPA-Enterprise (802.1X/EAP) are rejected; WPA3-Personal is not supported.
AP mode, hostapd, Wi-Fi Direct/P2P, WPS enrollment, and roaming
certificates/smart cards are out of scope.

## Architecture and license boundary

Wirelessd uses the upstream hostap station engine source subset embedded in
the `uinit-wirelessd` binary. The subset is pinned to
`d2f07c82a988b921842130e84c71f32f0334af71`; the repository manifest records
its files and hashes. This is not a separately spawned `wpa_supplicant`
program, and no runtime `wpa_supplicant` executable is needed.

1. The built-in hostap engine performs station association using `nl80211`;
   Urados configures and supervises it within `uinit-wirelessd`.
2. The vendored BSD-noticed `wpa_ctrl` code and the pinned embedded hostap
   source subset are compiled into `uinit-wirelessd`. Only the selected
   station-engine source subset is included; this is not the standalone
   upstream supplicant application.
3. Wirelessd and the optional `uinit-wlan-scan` link libnl (LGPL-2.1)
   dynamically. Wirelessd and `uinit-resolved` also use OpenSSL `libcrypto`
   dynamically. Wirelessd discovers the wireless interface via
   `/sys/class/net/*/phy80211`.

The component inventory, repository notices, and verification commands
(`ldd`, static-link refusal) are in
[`network/THIRD-PARTY-LICENSES.md`](../network/THIRD-PARTY-LICENSES.md).
The bundled `network/vendor/hostap/COPYING`, `network/vendor/hostap/README`,
and `network/vendor/hostap/embedded/UPSTREAM-MANIFEST.md` notices are installed under
`share/doc/uinit-network/hostap/`. The upstream notices and manifest describe
the pinned embedded subset as BSD-licensed; this documentation records those
repository notices and is not an independent legal determination.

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
| `test_wireless_e2e.sh` | Hostap accepts a punctuation-bearing SSID/PSK profile before hardware-free startup failure; retry/shutdown lifecycle and no external `wpa_supplicant` execution | None (temp `--root`; no hardware needed) |
| `test_e2e.sh` | DHCPv4/SLAAC/DNS in a private namespace | None |

Build variants:

```sh
make -C network WITHOUT_LIBNL_SCAN=1   # omit uinit-wlan-scan; wirelessd still uses libnl
make -C network STATIC_LIBNL=1         # refused: libnl must stay dynamic
```

Wirelessd and the optional scan helper need the libnl development package
(`libnl-3-dev` / `libnl-devel`); wirelessd and resolved also need OpenSSL
development headers/libraries for `libcrypto`. Netd needs only a C11
compiler and Linux UAPI headers.

## Configuration: `wirelessd.conf`

`uinit-wirelessd` reads `/data/system/etc/network/wirelessd.conf` (below
`--root` when staged). If the file is absent it uses defaults with no
configured networks (the embedded engine can scan but associates nowhere).
The format mirrors `netd.conf`: one `key = value` per line with
`#` comments, plus wpa-style `network { ... }` blocks:

```text
interface = auto              # "auto" or a name such as wlan0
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
```

Network keys: `ssid` (required, 1..32 octets), `psk` (8..63-character
passphrase or 64-hex raw PSK), `keymgmt` (`WPA-PSK` default or `NONE` for an
open network), `bssid` (pin to one AP), `priority` (higher wins),
`scan_ssid` (hidden-SSID probing), and `disabled`. WEP and `WPA-EAP`
profiles are rejected; at most 8 networks are allowed.
Unknown keys are errors reported with a line number, exactly as in
`netd.conf`.

On every start, wirelessd renders these profiles into
`run/network/wireless-engine.conf` (mode `0600`, atomic write) for the built-in
engine. Never edit the generated file; change
`wirelessd.conf` and restart wirelessd. `--check` validates the file and
prints the profiles **without secrets** (PSKs are never printed).

Validate without touching the network:

```sh
uinit-wirelessd --root /path/to/root --check
```

## Lifecycle

1. Wirelessd picks the interface (`interface =`, or the first
   `/sys/class/net` entry with a `phy80211`/`wireless` marker when
   `auto`), renders `wireless-engine.conf`, and initializes its embedded
   hostap station engine. It does not spawn an external supplicant.
2. The daemon uses the engine's control interface for commands (`STATUS`,
   `SCAN`, `REASSOCIATE`, `SIGNAL_POLL`) and an attached monitor for
   `CTRL-EVENT-CONNECTED`/`DISCONNECTED`/`TERMINATING`.
3. While disconnected with `scan_mode = periodic`, it issues `SCAN` every
   `scan_interval` seconds so the engine can find configured
   network. With `autoreconnect = yes` it issues `REASSOCIATE` after a
   disconnect.
4. On association it publishes `run/network/wireless-state.conf` (see
   below) and refreshes it every few seconds (RSSI, frequency).
5. If engine initialization fails or the engine exits, wirelessd logs the
   error and retries with exponential backoff (1 s doubling to 30 s).
6. On `SIGTERM`/`SIGINT`/`SIGHUP` it detaches, stops the engine, removes the
   state file, and exits 0.

## Runtime state

| Path (below `--root`) | Written by | Contents |
| --- | --- | --- |
| `run/network/wireless-engine.conf` | `uinit-wirelessd` | Generated hostap-engine config (mode 0600); contains PSKs |
| `run/network/wireless-state.conf` | `uinit-wirelessd` | `interface=`, `connected=yes/no`, and when associated `ssid=`, `bssid=`, `frequency=`, `signal_dbm=`, `updated_ms=` |
| `run/network/wpa_ctrl/<ifname>` | embedded hostap engine | Control sockets (commands + event monitors) |

`wireless-state.conf` is removed on startup and on shutdown so stale
association state never outlives the daemon.

## Scanning: `uinit-wlan-scan`

```sh
uinit-wlan-scan [--interface IFNAME] [--help] [--version]
```

Lists nearby BSSs via nl80211, one per line, tab-separated:
`SSID, BSSID, signal dBm, frequency MHz, encrypted, flags`. Hidden SSIDs
print with an empty SSID field. The helper triggers a scan, waits briefly,
and dumps results. It is optional: omit it with `WITHOUT_LIBNL_SCAN=1`.
Wirelessd still links libnl for its embedded `nl80211` station driver; both
wirelessd and the scan helper link libnl dynamically (see the license
boundary above).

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

Optional startup means missing hardware or a configuration error does not
stop boot. Deploy a `wirelessd.conf` matching the target device (interface
name, supported networks); no separate `wpa_supplicant` package or executable
is required by wirelessd.

## Privilege model

Wirelessd needs `CAP_NET_ADMIN` (interface up and `nl80211` operations) and
write access to the `--root` runtime tree. The embedded engine runs in the
wirelessd process and shares its privileges; on a production image, run it
under a dedicated service account with only the needed capabilities, and
keep `run/network/wireless-engine.conf` at mode `0600` (wirelessd enforces
this). The control-socket directory should be group-restricted on a
multi-user system so unprivileged users cannot drive the engine.

## Known limitations

- One wireless interface, station mode only. No AP/hostapd mode (run the
  system `hostapd` separately if needed; it is likewise BSD-3-Clause
  upstream and external).
- WPA3-Personal, WEP, WPA-EAP/802.1X, WPS enrollment, P2P/Wi-Fi Direct,
  hostapd/AP mode, and enterprise certificate workflows are unsupported.
- Association completion is event-driven (`CTRL-EVENT-CONNECTED`); if it
  does not happen within `connect_timeout` seconds while networks are
  configured, wirelessd logs it and re-issues `REASSOCIATE` (when
  `autoreconnect = yes`). The hostap engine remains authoritative for each
  individual attempt.
- Both wirelessd and `uinit-wlan-scan` need libnl at runtime. Building with
  `WITHOUT_LIBNL_SCAN=1` omits only the scan helper; wirelessd still requires
  its dynamic libnl dependency.

## Testing with real hardware

1. Build with `make network` and install the required dynamic libraries
   (libnl and OpenSSL `libcrypto`) in the target image.
2. Write `/data/system/etc/network/wirelessd.conf` for your AP (see above)
   and point `netd.conf` at the wireless interface.
3. Run `uinit-wirelessd --root / --check`, then start wirelessd and watch
   for `associated` in its log and `connected=yes` in
   `run/network/wireless-state.conf`.
4. Confirm netd binds a lease on the wireless interface and DNS resolves.
5. `uinit-wlan-scan` should list neighbouring BSSs; if `wpa_cli` is installed,
   `wpa_cli -p run/network/wpa_ctrl status` can be compared with the state file.
