# Third-party licenses: network component

This file records third-party source and runtime-library facts for the Urados
network component, based on the source notices and build/install rules in this
repository. It is an inventory, not legal advice or an independent conclusion
about every obligation that may apply to a distributor. It is the license
counterpart to [Wireless support](../docs/WIRELESS.md).

## Components and build boundary

| Component | Repository notice / license information | How it is used | Linking or runtime use |
| --- | --- | --- | --- |
| Urados network code (`network/src/`, `network/include/`) | Apache-2.0 (repo `LICENSE`) | `uinit-netd`, `uinit-resolved`, `uinit-wirelessd`, `uinit-wlan-scan` | Urados code; see each target's dependencies below. |
| Embedded hostap station-engine subset (`network/vendor/hostap/embedded/`) | The checked-in hostap `COPYING` and `README` state BSD licensing for post-2012-02-11 distributions. `embedded/UPSTREAM-MANIFEST.md` identifies upstream revision `d2f07c82a988b921842130e84c71f32f0334af71`, the included files, and retained per-file notices. | Station association and WPA/WPA2-Personal/open network support within `uinit-wirelessd`. WEP and WPA-EAP are rejected. | Embedded upstream source is compiled into `uinit-wirelessd`; this is not a separately built or spawned `wpa_supplicant` executable. The subset and its licensing description are as represented by the checked-in notices and manifest. |
| hostap `wpa_ctrl` client (`network/vendor/hostap/src/common/wpa_ctrl.c/.h`) | BSD notice; see `vendor/hostap/COPYING`, `vendor/hostap/README`, and `third_party/BSD-3-Clause.txt`. | Control-interface code used by wirelessd with its embedded engine. | Vendored source, compiled into `uinit-wirelessd`; BSD notice is installed under `share/doc/uinit-network/`. |
| Urados shims (`vendor/hostap/src/utils/{includes,os}.h`, `vendor/hostap/src/common/common.h`, `src/hostap-os.c`) | Urados-authored (Apache-2.0) | Portability support for hostap code. | Compiled in; these are not upstream hostap source files. |
| libnl 3 (`libnl-3`, `libnl-genl-3`) | LGPL-2.1; see `third_party/LGPL-2.1.txt`. | `nl80211` operations in `uinit-wirelessd` and optional scan enumeration in `uinit-wlan-scan`. | **Dynamic only** in both binaries (`-Wl,-Bdynamic`); `STATIC_LIBNL` is refused. `WITHOUT_LIBNL_SCAN=1` omits only the scan helper; wirelessd still uses libnl. |
| OpenSSL `libcrypto` | OpenSSL 3 uses Apache-2.0; pre-3.0 releases use the OpenSSL License. | Embedded hostap station-engine crypto in `uinit-wirelessd`; DNSSEC verification in `uinit-resolved`. | Dynamic library dependency for both binaries. |
| Linux UAPI headers (`linux/nl80211.h`, `linux/rtnetlink.h`, and related headers) | Some carry `GPL-2.0 WITH Linux-syscall-note` notices. | Kernel ABI constants and structures. | Header use only; this row does not describe copying kernel implementation code. Preserve applicable header notices. |

The hostap upstream `COPYING`, `README`, and `embedded/UPSTREAM-MANIFEST.md`
are installed by both the network and top-level `make install` rules at
`share/doc/uinit-network/hostap/`. The BSD and LGPL license texts and this
inventory are installed at `share/doc/uinit-network/`.

## What the hostap notices say

The checked-in upstream `README` says that the programs are licensed under
the BSD license with the advertisement clause removed. `COPYING` describes
the project's change, effective February 11, 2012, from BSD/GPL-v2 dual
licensing to the BSD option for subsequent distributions. The embedded
manifest identifies the selected source subset as coming from the pinned
revision above and says original per-file notices are retained. These are the
repository's recorded upstream notices and source provenance; they are not an
independent audit or legal determination of every included file or use.

The standalone upstream `wpa_supplicant` application is not launched at
runtime. Urados compiles the manifest-listed station-engine subset into
`uinit-wirelessd`; do not describe this as an external executable dependency.
The subset is not the full upstream application or feature set.

## Dynamic library facts

The build links libnl dynamically in both `uinit-wirelessd` and
`uinit-wlan-scan` (when the optional scanner is built). `STATIC_LIBNL` is
explicitly rejected. OpenSSL `libcrypto` is dynamically linked by
`uinit-wirelessd` and `uinit-resolved`. Check the actual target image and
loader configuration to confirm the required shared libraries are present.

The repository installs the LGPL-2.1 license text alongside the network
license inventory. This records the selected dynamic-linking and notice
packaging approach; it is not a conclusion that any particular distribution
meets every requirement applicable to its circumstances. Distributors should
review the precise library versions, notices, and applicable license terms.

## Verifying the link boundary

```sh
make -C network
ldd network/build/uinit-wirelessd   # includes dynamic libnl and libcrypto dependencies
ldd network/build/uinit-wlan-scan   # dynamic libnl dependencies, if built
ldd network/build/uinit-resolved   # dynamic libcrypto dependency
make -C network STATIC_LIBNL=1      # must fail with an explanatory error
```

## Updating the embedded source

The embedded source subset and SHA-256 inventory are recorded in
`vendor/hostap/embedded/UPSTREAM-MANIFEST.md`. For a re-sync, update the
manifested upstream revision and hashes, retain upstream per-file notices,
and review the applicable upstream `COPYING` and `README`. Do not infer a
source file's licensing from the overall project description alone.
