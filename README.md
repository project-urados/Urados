# Urados

Urados is a full operating system built around a secure, native Linux application runtime. It provides the system foundation, device integration points, package lifecycle, and application isolation needed to operate a complete device or product environment. Application isolation uses standard UNIX users, file modes, and `no_new_privs`; there is no SELinux policy.

The creators of Urados also offer selected parts of the operating system as open-source software under the name **Urados Open Source Software (UOSS)**. UOSS lets you integrate useful Urados components—such as package management, signing, application sandboxing, policy, and supporting system utilities—into another operating system or existing product without adopting the entire Urados OS. The availability and license of each component are defined by the component’s source repository and license.

It provides system components and utilities, including the initial network stack:

- `urdev` creates an app project, validates its manifest, generates signing material or a CSR, and builds a signed package.
- `pyappc` is a C-based Python 3 application compiler: it packs `py/` modules into a `.pyz` zipapp of `.py` source files, can build Appconfig-declared C shared libraries directly into `lib/` without a Makefile, and delegates signing to `urdev`. `urpkg` runs the `.pyz` entry with the device Python 3 (`/urados/bin/python3` by default, set with `--python`).
- `urpkg` verifies, installs, starts, stops, updates and uninstalls signed packages on a device.
- `uinit` is the native init system. It can run as PID 1 or validate and boot a staged root during development.
- `uinit-netd` configures one link dual-stack (IPv4 via DHCP or static, IPv6 via SLAAC or static) and publishes its DNS servers. `uinit-resolved` is a loopback DNS forwarder for those servers. `uinit-wirelessd` embeds a hostap station engine for WPA/WPA2-Personal and open Wi-Fi networks; libnl and OpenSSL `libcrypto` remain dynamic dependencies, and no external `wpa_supplicant` executable is required. See [`docs/NETWORK.md`](docs/NETWORK.md) and [`docs/WIRELESS.md`](docs/WIRELESS.md).
- `usysctl` supervises configured system services and provides a local command-line control interface.
- `grow-ext4-early` (in `initvendorfs/`) grows the Urados data partition and ext4 filesystem in place at every boot, before `/data` is mounted. It lives on the read-only vendor partition with PID 1 — the initramfs that is not in RAM. See [`docs/INITVENDORFS.md`](docs/INITVENDORFS.md). See [`docs/GROW-DATA-PARTITION.md`](docs/GROW-DATA-PARTITION.md) for using the grower by hand.

A separate system-app class exists for administrator-approved components. System apps use a separate trust root and broader system command PATH, and run under a dedicated non-root account with their private group plus supplementary GID 0. This grants only ordinary root-group file permissions—not root's permission bypass—and the system app's own runtime tree remains root-owned and read/execute-only. They must be installed with `urpkg install --system`. See [`docs/PACKAGE-MANAGER.md`](docs/PACKAGE-MANAGER.md#system-apps).

At runtime, each app gets its own Unix UID and private primary group. User apps also receive supplementary GID 1000; system apps instead receive supplementary GID 0. Private data homes and root-owned read/execute-only runtime trees isolate app state and code. App names are restricted to `[a-z_][a-z0-9_-]*` (at most 32 bytes) so they are safe as both user names and ext4 file and folder names.

![Urados package-manager lifecycle](docs/images/flow.png)

![Uinit boot and unit execution flow](docs/images/uinit.png)

## BIG NEWS

Urados is officially scheduled for release sometime between early and late 2027!

## Status and scope

Urados is intended to be used as a complete operating system, while other systems can adopt the components published as UOSS independently. This repository documents and implements the Urados application runtime and its supporting system components; it is not a general-purpose desktop package ecosystem. Device integration requires an administrator-managed trust directory and the `/urados` runtime layout. The staged `--root` mode used by tests is useful for development, but it is **not** a security boundary.

## Urados OS and UOSS

**Urados OS** is the complete operating-system offering: an integrated system image and platform that can be adapted for a device or product. It includes the surrounding system configuration and integration required to boot, manage, secure, update, and run applications on a target device.

**Urados Open Source Software (UOSS)** is the open-source software made available from the Urados platform for reuse outside the complete OS. Organizations can select and integrate individual UOSS components into their own operating systems, firmware, distributions, or products. For example, this repository’s package manager, developer tooling, signing workflow, and filesystem layout are designed as separable building blocks as well as parts of the broader Urados platform.

UOSS is intended to make collaboration and integration practical: adopters can use the parts they need, contribute improvements, and maintain their own system integration. Review the repository and component licenses before redistribution or commercial deployment; open-source availability does not imply that every Urados OS service, image, configuration, or integration is included in UOSS.

## How it works

1. A publisher creates an app directory containing `manifest.xml` and an `app/` payload.
2. `urdev pack` hashes the package contents and creates an APK/JAR-style SHA-256 metadata set: `META-INF/MANIFEST.MF`, `META-INF/CERT.SF`, and `META-INF/CERT.SIG`. The package also carries the publisher leaf certificate and any intermediate certificates in `SIGNER_CERTS.pem`.
3. A device administrator installs only public, self-signed CA roots as `.crt` files in `/etc/urados/keys/`.
4. `urpkg install` accepts a local path or HTTP(S) URL, verifies the certificate chain and package metadata, stores the verified archive as a root-owned `0600` file, creates the app account, creates its UID-owned private data home, and configures persistent package permissions.
5. At boot, Uinit removes a stale `/run` symlink if present, mounts `/run` as tmpfs, and creates `/run/app` as `root:root 0711`. `urpkg start` validates that init-managed parent, takes the installed per-app lock, verifies the root-owned archive through a pinned file descriptor, extracts a fresh payload into `/run/app/<name>`, atomically publishes it, and launches the mapped manifest entry.
6. The launch runs in a forked child that drops to the app UID and private primary GID, sets only the class-specific supplementary group (1000 for user apps, 0 for system apps), makes root unrecoverable, sets `no_new_privs`, enters the persistent app data home, and clears the inherited environment before exec.

A failed verification or extraction does not replace the previous complete runtime tree. The trusted archive is the source of truth for package verification.

## Repository layout

| Path | Purpose |
| --- | --- |
| `pkg_mgr/src/` | C implementation of `urpkg`, `urdev`, packaging, verification, extraction, and app launch. |
| `pkg_mgr/include/` | Shared package-manager definitions and public internal interfaces. |
| `pkg_mgr/tests/` | Certificate, extraction-limit, and staged end-to-end tests. |
| `apps/` | PyApp source projects, including the System UI compositor and SQLite3/ctypes example. |
| `pyapp/` | C PyApp compiler, build rules, and compiler tests. |
| `init/src/` | Uinit boot, unit parsing, mounts, process execution, and supervision. |
| `init/include/` | Uinit public internal definitions and paths. |
| `init/tests/` | Uinit parser, staged boot, identity, mount, and PID 1 tests. |
| `init/examples/` | Example identity file and unit tree for `make -C init check-example`. |
| `ipc/setup-ipc-user.sh` | Creates the optional group-owned IPC runtime directory. |
| `usysctl/` | Independent XML-configured service supervisor and control client. |
| `network/` | C sources for `uinit-netd` (link and dual-stack manager), `uinit-resolved` (DNS forwarder), `uinit-wirelessd` (wireless association), and `uinit-wlan-scan` (optional nl80211 scan helper). |
| `initvendorfs/` | Early-boot vendor partition components: `grow-ext4-early` grows the data partition/ext4 at every boot. See [`docs/INITVENDORFS.md`](docs/INITVENDORFS.md). |
| `docs/APP-SANDBOX.md` | Detailed filesystem, permission, process, and migration model. |
| `docs/CODE-SIGNING.md` | Publisher, CA operator, and device administrator signing workflow. |
| `docs/BUILD.md` | Dependencies, build modes, tests, installation, and static Uinit linking. |
| `docs/PACKAGE-MANAGER.md` | `urdev` and `urpkg` workflow, commands, package format, and trust setup. |
| `docs/UINIT.md` | Uinit boot layout, unit syntax, options, tests, and integration checklist. |
| `docs/NETWORK.md` | Network services: configuration, lifecycle, DNS forwarding, tests, and Uinit integration. |
| `docs/WIRELESS.md` | Wireless services: `wirelessd.conf`, lifecycle, scan helper, license boundary, and testing. |

## Build requirements

Urados is written in C11. Install the platform-specific development packages described in [`docs/BUILD.md`](docs/BUILD.md), then choose a build:

```sh
make -j2              # all components and utilities
make pkg_mgr -j2      # urpkg and urdev only
make pyapp            # C-only PyApp compiler
make uinit -j2        # Uinit only
make usysctl -j2      # usysctl service supervisor and client only
make network          # uinit-netd, uinit-resolved, uinit-wirelessd, uinit-wlan-scan
make grow-data        # grow-ext4-early (initvendorfs) utility
make initvendorfs     # same, by component name
```

The resulting binaries are placed in:

- `pkg_mgr/build/urpkg` — device package manager
- `pkg_mgr/build/urdev` — developer and publisher tool
- `pyapp/build/pyappc` — C-only Python application compiler
- `init/build/uinit` — init system
- `usysctl/build/usysctl` — service supervisor and control client (built from `usysctl/`)
- `network/build/uinit-netd` — network manager
- `network/build/uinit-resolved` — DNS forwarder
- `network/build/uinit-wirelessd` — wireless association manager
- `network/build/uinit-wlan-scan` — wireless scan helper (dynamic libnl)

To statically link one `pkg-config` library and its dependencies into Uinit only:

```sh
make uinit STATIC_LIB=blkid
```

The top-level Makefile also builds `usysctl` through `make usysctl`. To install
all user-space binaries using the top-level Makefile:

```sh
sudo make install
```

## Create and sign an app

Create a project skeleton:

```sh
urdev init ./my-app my-app 1.0.0
```

Put the application entry point and other payload files under `./my-app/app/`. The generated manifest uses the canonical logical prefix `apps/<entry>`, which `urpkg start` maps to `/run/app/<name>/<entry>`. Older `system_cache/app/<entry>` manifests remain accepted for compatibility. Validate the project before packaging:

```sh
urdev check ./my-app
```

Generate a publisher key and CSR locally. Keep the private key on the publisher machine:

```sh
urdev keygen company-private.pem company-public.pem
urdev csr company-private.pem company.csr \
  --country US \
  --organization "Example Company" \
  --common-name "Example Publisher"
```

After a CA approves the CSR, concatenate the publisher leaf certificate followed by any intermediate certificates, then package the app:

```sh
cat company-signing.crt issuing-intermediate.crt > company-chain.pem
urdev pack ./my-app my-app-1.0.0.zip \
  --key company-private.pem \
  --cert company-chain.pem
```

The package private key is never copied into the ZIP. The certificate chain must be for code signing, and the device must trust the chain through an installed CA root. See [`docs/CODE-SIGNING.md`](docs/CODE-SIGNING.md) for certificate requirements and the complete workflow.

## Verify, install, and start

Install the device administrator’s public CA root under `/etc/urados/keys/`, then verify a package before installation:

```sh
sudo install -d -m 0755 /etc/urados/keys
sudo install -m 0644 urados-root.crt /etc/urados/keys/urados-root.crt
urpkg verify my-app-1.0.0.zip
```

Install from a local path or HTTP(S) URL:

```sh
sudo urpkg install my-app-1.0.0.zip
sudo urpkg start my-app -- hello world
```

`install` stores the signed archive and creates the app's data home and persistent permissions. The init system mounts `/run` as tmpfs and creates `/run/app` as root-owned mode `0711` during boot; `start` validates that parent, verifies the archive, and freshly extracts its payload into `/run/app/<name>` before executing it. Persistent app data is stored under `/data/app/<name>/data`; `apps/` is the logical manifest entry prefix and is mapped to the runtime payload root. The old `system_cache/app/` prefix remains accepted for package compatibility.

For staged testing without touching the host’s `/data` or account files, use the `--root DIR` option. This mode is intentionally not a production security boundary.

## Security model

The main boundaries are:

- **Package authenticity:** certificate chain validation, code-signing EKU and key usage checks, publisher signature verification, and SHA-256 metadata verification for every package file.
- **Trusted storage:** installed archives live at `/data/app_progs/<name>.zip`, owned by `root:root` with mode `0600`; per-app locks serialize installation and start operations.
- **Filesystem isolation:** each app has a distinct Unix UID and a dedicated primary group named after the app. Private `0700` data homes and root-owned `0550` runtime trees (grouped to the app's private group for user apps and GID 0 for system apps) prevent apps from changing verified runtime code.
- **Process confinement:** user apps run with their private group plus GID 1000; system apps run with their private group plus GID 0. Both use a non-root UID, cannot regain root, and have `no_new_privs` set. Membership in a group grants only the access allowed by that file's group mode bits; it does not confer root's DAC bypass.
- **Name safety:** app names are limited to `[a-z_][a-z0-9_-]*`, so they cannot contain path separators, dots, or other characters unsafe in a file name.

Known limits: each app owns its private data home and can change its permissions or expose data it stores there. User apps share GID 1000, so any files explicitly made accessible to that group are shared with them. System apps share GID 0 permissions and can read or modify root-group files only where the file's group mode bits allow it; they cannot access owner-only files or bypass DAC as root. An app can also execute programs from its data home unless the filesystem is separately mounted `noexec`, and interpreted scripts remain unrestricted. See [`docs/APP-SANDBOX.md`](docs/APP-SANDBOX.md) for the permission model and its limits.

The signed archive is the source of truth; package code is freshly verified and extracted for every start. Neither `apps/` nor the legacy `system_cache/app/` prefix is a persistent directory; both are logical manifest paths. Interpreted shell scripts remain a separate consideration: a trusted shell can interpret a readable script even when the kernel would deny direct execution of that script file.

## Tests

Build and run the package-manager certificate and staged end-to-end suites with:

```sh
make test
```

The end-to-end suite additionally needs passwordless `sudo` and standard filesystem tools. It stages its account and filesystem changes under `pkg_mgr/build/test/root`, so no real account or `/data` path is touched.

Passing staged tests does not prove the layout on a device. On the target, verify that each app runs as its own UID and that one app cannot read or write another app's runtime or data by default.

Run the Uinit parser, staged boot, identity, mount, and PID 1 tests with:

```sh
make -C init test
```

For a configuration-only check that performs no mounts or commands:

```sh
make -C init check-example
```

## Documentation

- [Building Urados](docs/BUILD.md)
- [Package manager and developer tools](docs/PACKAGE-MANAGER.md)
- [Uinit init system](docs/UINIT.md)
- [App filesystem and execution model](docs/APP-SANDBOX.md)
- [X.509 package signing](docs/CODE-SIGNING.md)
- [Service supervisor and control client](docs/SYSCTL.md)
- [initvendorfs: early boot from the read-only vendor partition](docs/INITVENDORFS.md)
- [Growing the data partition by hand](docs/GROW-DATA-PARTITION.md)
- [Package-manager lifecycle diagram](docs/images/flow.png)
- [Uinit boot-flow diagram](docs/images/uinit.png)

## License

Urados is licensed under the [Apache License 2.0](LICENSE).
