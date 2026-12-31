# hw-init

`hw-init` is a small native early-boot hardware initializer for Urados. It configures the kernel firmware-class search path, loads explicitly configured boot-critical modules, discovers hardware from multiple sysfs namespaces, and invokes `/sbin/modprobe` for each discovered hardware alias. It can also monitor kernel uevents for devices added after the initial scan.

The program intentionally delegates dependency resolution, aliases, soft dependencies, and module verification to `modprobe`/kmod. It does not attempt to load every `.ko` file blindly.

## Build

Build a dynamically linked development binary:

```sh
make -C hw-init
```

Build a standalone statically linked binary suitable for a minimal initvendorfs image:

```sh
make -C hw-init clean
make -C hw-init STATIC=1
file hw-init/hw-init
```

Static linking requires a static libc development package in the build environment. The binary still requires a compatible `/sbin/modprobe` at runtime; `modprobe` is intentionally executed as a separate process so its module configuration and metadata remain authoritative.

## Module layout

The default module root is `/`. `hw-init` first looks for the active tree at
`/modules/$(uname -r)` and falls back to `/lib/modules/$(uname -r)` when that
path is absent:

```text
/modules/$(uname -r)/
# or
/lib/modules/$(uname -r)/
```

For an early vendor root, invoke with `--module-root /vendor`. `hw-init`
enters that root with `chroot()` before executing `modprobe`, so BusyBox sees
its normal compiled-in layout. Within a custom root, `/modules` is preferred
and `/lib/modules` is the fallback:

```text
/vendor/modules/$(uname -r)/
# or
/vendor/lib/modules/$(uname -r)/
```

The selected tree must be generated for the running kernel and include
`modules.dep`, `modules.alias`, and related metadata. BusyBox must be built
with a matching default modules directory (`/modules` or `/lib/modules`), or
the selected location must be exposed through that compiled-in path. The
selected root must also contain the configured `modprobe` path. `modules.alias`
is required for automatic modalias-to-module resolution; explicitly configured
modules do not require an alias entry.

The invocation is compatible with BusyBox `modprobe` because it uses only:

```text
modprobe MODULE_OR_MODALIAS
```

It does not pass kmod-only `-d` or `-S` options. If `--modprobe` points directly
to a BusyBox binary, such as `/bin/busybox`, `hw-init` executes that binary with
`argv[0]` set to `modprobe`, which is the portable multi-call applet form. A
normal `/sbin/modprobe` BusyBox symlink works too.

## Configuration and hardware discovery

The default module policy is:

```text
/etc/hw-modules.conf
```

Override it with `--config FILE`. If the policy file is absent, `hw-init` still performs automatic hardware discovery.

Without `--sysfs-root`, the initial scan checks all of these namespaces when they exist:

```text
/sys/devices
/sys/bus
/sys/class
/sys/block
/sys/dev
/sys/firmware
/sys/kernel
```

The scanner only follows real directories and deliberately does not follow sysfs
symlinks, preventing cycles and duplicate traversal. Hardware aliases are
deduplicated, matched against `modules.alias`, and converted to real module
names before calling `modprobe`. Aliases for built-in drivers or devices with
no module are therefore skipped instead of producing misleading “module not
found” warnings. This covers PCI, USB, platform, ACPI, virtio, block, network,
input, sound, firmware-created, and less common bus devices that expose a
kernel `modalias`.

Use `--sysfs-root DIR` to restrict discovery to a test tree or a specific
namespace.

## Firmware

Built-in drivers can request firmware before userspace starts. For that case, set the kernel command line to include:

```text
firmware_class.path=/firmware
```

For modules loaded by `hw-init`, the path can be written through sysfs:

```sh
hw-init --firmware /firmware
```

The firmware directory must already be mounted and visible when the program runs. A later `sys-fw-manager` invocation can add mutable post-root firmware directories.

## Examples

Initial scan from a vendor root:

```sh
/vendor/bin/hw-init \
  --module-root /vendor \
  --firmware /firmware \
  --config /etc/hw-modules.conf
```

Initial scan followed by hotplug monitoring:

```sh
/vendor/bin/hw-init \
  --module-root /vendor \
  --firmware /firmware \
  --config /etc/hw-modules.conf \
  --monitor
```

Use `--check` to validate the kernel release, module tree, firmware directory, and configuration without invoking `modprobe`.

## Exit status

`0` means initialization completed successfully. Required module failures, invalid paths, firmware-path failures, or strict scan failures return `1`. Command-line errors return `2`. Optional modules and aliases without a matching driver are logged and do not fail normal boot.
