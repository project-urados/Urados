# Third-party licenses: network component

This file records every third-party component that Urados network binaries
link, vendor, or spawn, and how the build keeps the Urados codebase
Apache-2.0 (and usable under BSD/proprietary terms) without GPL or LGPL
copyleft obligations. It is the license counterpart to
[Wireless support](../docs/WIRELESS.md).

## Rule

No GPL-licensed code is linked, vendored, or copied into Urados. LGPL code
may only appear as a dynamically linked library in a separate helper
process, never statically linked and never linked into a daemon. Anything
copyleft-adjacent must sit behind a process boundary (a Unix socket, a
pipe, or a CLI) so that the Urados binary remains a mere client of an
independent program.

## Components

| Component | License | How it is used | Linking |
| --- | --- | --- | --- |
| Urados network code (`network/src/`, `network/include/`) | Apache-2.0 (repo `LICENSE`) | `uinit-netd`, `uinit-resolved`, `uinit-wirelessd`, `uinit-wlan-scan` | — |
| hostap `wpa_ctrl` client (`network/vendor/hostap/src/common/wpa_ctrl.c/.h`) | BSD-3-Clause (Jouni Malinen / hostap contributors) | Unix-socket control client used by `uinit-wirelessd` to talk to `wpa_supplicant` | Vendored source, compiled in. License text: `third_party/BSD-3-Clause.txt` (installed to `share/doc/uinit-network/`). |
| Urados shims for the vendored client (`vendor/hostap/src/utils/{includes,os}.h`, `vendor/hostap/src/common/common.h`, `src/hostap-os.c`) | Apache-2.0 (Urados-authored) | Minimal `os_*` portability layer so upstream `wpa_ctrl.c` compiles unmodified | Compiled in. Not upstream hostap code. |
| `wpa_supplicant` (system binary) | BSD-3-Clause upstream | External child process spawned by `uinit-wirelessd`; performs association, 4-way handshake, EAP | **Not linked.** Separate process, separate package. Wirelessd speaks its documented control-socket protocol. |
| libnl 3 (`libnl-3`, `libnl-genl-3`) | LGPL-2.1 | `nl80211` scan enumeration in `uinit-wlan-scan` only | **Always dynamic** (`-Wl,-Bdynamic`). Never static, never vendored. The Makefile refuses `STATIC_LIBNL`. Omit the helper with `WITHOUT_LIBNL_SCAN=1`. License text: `third_party/LGPL-2.1.txt` (installed to `share/doc/uinit-network/`). |
| OpenSSL `libcrypto` | Apache-2.0 (OpenSSL 3) / OpenSSL License (pre-3.0) | DNSSEC verification in `uinit-resolved` (pre-existing) | Dynamic (as before this change). |
| Linux UAPI headers (`linux/nl80211.h`, `linux/rtnetlink.h`, …) | GPL-2.0 WITH Linux-syscall-note | Kernel ABI constants and structs | Headers only; the syscall note permits userspace use. No kernel code is copied. |

## Why this satisfies the LGPL

`uinit-wlan-scan` is a small standalone executable that dynamically links
`libnl-genl-3.so`/`libnl-3.so`. Under LGPL-2.1 §6, a work that merely uses
the library through shared-library linking may be distributed under terms
of the distributor's choice provided that: the library notices and license
are supplied, the user can replace the shared library (dynamic linking
provides this), and the library's own license is not misrepresented. The
build enforces the dynamic part mechanically (`-Wl,-Bdynamic`, refusal of
`STATIC_LIBNL`, `ldd` shows `.so` dependencies). The LGPL-2.1 text is
shipped as `third_party/LGPL-2.1.txt` and installed (by both
`network/Makefile` and the top-level `Makefile`) alongside this file
under `share/doc/uinit-network/`, so the library notices and license
accompany the binaries as §6 requires.

No Urados daemon links libnl. If a future feature needs an LGPL library in
a daemon, it must follow the same rule: dynamic linking only, notices
shipped, and preferably a process boundary instead (as with
`wpa_supplicant`).

## Why this satisfies the BSD requirement for hostap

hostap has been BSD-3-Clause-only since 2012 (the earlier BSD/GPL dual
license was retired; see `vendor/hostap/COPYING`). The vendored files
retain their upstream copyright notices. Redistribution in binary form
must reproduce the BSD notice in documentation — `make install` copies
`third_party/BSD-3-Clause.txt` alongside the binaries. The full
`wpa_supplicant` program is **not** vendored or linked; only the small
control-interface client library is, which is exactly the part upstream
intends for embedding in frontends (it is what `wpa_cli` links).

## Verifying the boundary

```sh
make -C network
ldd network/build/uinit-wirelessd   # libc only — no libnl, no supplicant code
ldd network/build/uinit-wlan-scan   # libnl-genl-3.so, libnl-3.so (dynamic)
ldd network/build/uinit-netd        # libc only
make -C network STATIC_LIBNL=1      # must fail with an explanatory error
```

## Updating the vendored client

`vendor/hostap/src/common/wpa_ctrl.c` and `wpa_ctrl.h` are kept
byte-for-byte identical to upstream hostap so they can be re-synced.
Do not edit them in place; put Urados adaptations in the shim headers or
in `src/hostap-os.c`. Record the upstream commit/tag in the commit message
when re-syncing, and re-check `third_party/BSD-3-Clause.txt` against the
new upstream `COPYING`.
