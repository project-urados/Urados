# Building Urados

The root build covers independently buildable native C components:

- **Package manager (`pkg_mgr/`)** — builds `urpkg` and `urdev`.
- **Uinit (`init/`)** — builds the `uinit` init system.
- **Network stack (`network/`)** — builds `uinit-netd` (link/IPv4+IPv6 manager), `uinit-resolved` (loopback DNS forwarder), `uinit-wirelessd` (embedded hostap station engine for WPA/WPA2-Personal and open Wi-Fi; dynamically linked to libnl and OpenSSL `libcrypto`), and `uinit-wlan-scan` (optional nl80211 scan helper; omit with `WITHOUT_LIBNL_SCAN=1`). No external `wpa_supplicant` executable is required.

The repository also contains an independent service-management component:

- **usysctl (`usysctl/`)** — builds the `usysctl` service supervisor and local control client.
- **Partition grow utility (`initvendorfs/`)** — builds `grow-ext4-early`, which grows the existing Urados data partition and ext4 filesystem at every boot (before `/data` is mounted). See [initvendorfs](INITVENDORFS.md).

The repository root Makefile delegates to each component Makefile. A component target checks only that component's dependencies, so you can build Uinit without installing the package-manager libraries, or build the package manager without installing `libblkid`.

## Dependencies

All builds require:

- a C11 compiler (`gcc` or `clang`)
- GNU Make
- `pkg-config`

The package manager additionally requires development metadata and libraries for:

- libxml2 (`libxml-2.0`)
- libzip (`libzip`)
- libcurl (`libcurl`)
- OpenSSL 3 (`libcrypto`)

Uinit additionally requires the util-linux `libblkid` development package (`blkid`).

`usysctl` requires the libxml2 development package (`libxml-2.0`). Its
component Makefile is invoked by the root `make` targets.

The partition grow utility (`grow-ext4-early`, in `initvendorfs/`) has no
compile-time libraries beyond libc and is built static for the vendor
partition (`make -C initvendorfs STATIC=1`). At runtime it parses GPT/MBR
and the ext4 superblock directly and execs only `resize2fs` (by absolute
path), because the read-only vendor partition ships no `blkid`, `parted`,
or `partprobe`. See [initvendorfs](INITVENDORFS.md) and [the manual
partition-growth guide](GROW-DATA-PARTITION.md).

The network component uses the C standard library and Linux UAPI headers.
`uinit-resolved` and the embedded hostap station engine in `uinit-wirelessd`
link OpenSSL `libcrypto` dynamically. The wireless daemon embeds hostap’s
BSD-3-Clause station-engine source and dynamically links libnl for nl80211;
the standalone scan helper also links libnl. libnl is LGPL-2.1, so static
libnl linking is refused by the build. Upstream notices and the source subset
are documented in `network/THIRD-PARTY-LICENSES.md`. The network end-to-end
test needs unprivileged user and network namespaces (`unshare -rn`) and skips
when they are unavailable.

### Debian or Ubuntu

```sh
sudo apt update
sudo apt install \
  build-essential pkg-config \
  libxml2-dev libzip-dev libcurl4-openssl-dev libssl-dev \
  libblkid-dev libnl-3-dev libnl-genl-3-dev
```

If you only need Uinit:

```sh
sudo apt install build-essential pkg-config libblkid-dev
```

If you only need `usysctl`:

```sh
sudo apt install build-essential pkg-config libxml2-dev
```

The System UI GPU renderer (`apps/system-ui`, `liburados_render.so`) needs
Mesa EGL/GLES2 and GBM/libdrm headers:

```sh
sudo apt install \
  libegl-dev libgles-dev libgbm-dev libdrm-dev \
  libegl-mesa0 libgl1-mesa-dri
```

### Fedora or RHEL-like systems

```sh
sudo dnf install \
  gcc make pkgconf-pkg-config \
  libxml2-devel libzip-devel libcurl-devel openssl-devel \
  libblkid-devel
```

If you only need Uinit:

```sh
sudo dnf install gcc make pkgconf-pkg-config libblkid-devel
```

If you only need `usysctl`:

```sh
sudo dnf install gcc make pkgconf-pkg-config libxml2-devel
```

Runtime libraries alone are not enough; the `pkg-config` files and development headers must also be installed.

## Build commands

Run these commands from the repository root:

```sh
# Build both components (the default).
make -j2

# Build only the package manager and developer tool.
make pkg_mgr -j2

# Build only Uinit.
make uinit -j2

# Build only usysctl.
make usysctl -j2

# Build only the network commands.
make network -j2

# Build the UUID-guarded data-partition growth utility.
make grow-data
make initvendorfs
```

The output files are:

| Target | Output |
| --- | --- |
| `make pkg_mgr` | `pkg_mgr/build/urpkg`, `pkg_mgr/build/urdev` |
| `make uinit` | `init/build/uinit` |
| `make usysctl` | `usysctl/build/usysctl` |
| `make network` | `network/build/uinit-netd`, `network/build/uinit-resolved`, `network/build/uinit-wirelessd`, `network/build/uinit-wlan-scan` |
| `make grow-data` / `make initvendorfs` | `initvendorfs/build/grow-ext4-early` |
| `make` | all component binaries |

The same commands can be run inside `pkg_mgr/` or `init/` when working on one
component directly. The `usysctl` component can also be built directly with
`make -C usysctl` when needed. Its output is `usysctl/build/usysctl`. See [the
usysctl guide](SYSCTL.md) for configuration, installation, service lifecycle,
access control, and tests.

## Selective static linking for Uinit

Uinit supports static linking of one `pkg-config` module and the libraries that module declares as dependencies. The option applies only to Uinit; it does not change package-manager linking.

For the current Uinit dependency:

```sh
make uinit STATIC_LIB=blkid
```

`STATIC_LIB` is a `pkg-config` module name, not an arbitrary `-l` argument. The build uses `pkg-config --libs --static STATIC_LIB`, then enables static linking only while those library flags are processed. The selected static archives must be installed by the platform's development packages. An unknown module, or a module with no static link flags, stops with an error before compilation.

Use a normal build when a static archive is unavailable:

```sh
make uinit
```

## Tests and checks

### Package manager

```sh
make test
```

This builds the package manager and `usysctl`, runs the package-manager
certificate, extraction-limit, and staged end-to-end suites, then runs the
`usysctl` end-to-end suite. The package-manager end-to-end suite requires
passwordless `sudo` and the host's normal filesystem tools. Its staged root is
under `pkg_mgr/build/test/root`; it does not intentionally modify the host's
`/data` tree or account database. The `usysctl` suite uses private configuration
and socket paths.

The network tests are included in `make test`: option and configuration checks,
plus wireless configuration checks and a fake-supplicant end-to-end run,
plus an end-to-end run of both daemons against a fake DHCP/DNS peer inside a
private network namespace. They never change host interfaces. Run them alone
with `make -C network test`.

### Uinit

```sh
make -C init test
```

The Uinit suite includes parser tests, staged configuration and process tests, identity-drop tests, and mount tests. Mount, identity, and PID 1 scenarios need passwordless `sudo`; loop-device tests also need `losetup`, `sfdisk`, and `mkfs.ext4`.

For a quick configuration-only validation:

```sh
make uinit
make -C init check-example
```

`check-example` runs the example tree with `--check`; it parses reachable units and performs no mounts or commands.

## Installation

The root `install` target installs the package-manager tools into `/urados/local/bin`, the relocated local-install destination:

```sh
sudo make install
```

Override the destination when packaging a filesystem image:

```sh
make install DESTDIR="$PWD/stage" PREFIX=/urados
```

This creates `stage/urados/bin/urpkg`, `urdev`, `uinit-netd`,
`uinit-resolved`, `uinit-wirelessd`, and `uinit-wlan-scan`, along with the
other installable utilities. Network license notices are installed to
`share/doc/uinit-network/`.

Uinit is a boot component and does not have a generic `make install` destination. Install it into the target image's intended PID 1 location as part of the image or initramfs integration, preserving the target system's ownership, mode, and boot configuration.

## Cleaning

```sh
make clean
```

This removes all component build directories. To clean one component only, use
`make -C pkg_mgr clean`, `make -C init clean`, `make -C usysctl clean`, or
`make -C network clean`.
