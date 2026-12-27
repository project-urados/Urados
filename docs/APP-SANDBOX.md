# App filesystem and execution model

Urados gives each app exactly one Unix user and one dedicated primary group, both named after the package. At launch, a user app also receives supplementary GID 1000; a system app instead receives supplementary GID 0. Access isolation uses ordinary Unix ownership, mode bits, distinct UIDs/GIDs, and the kernel `no_new_privs` flag. POSIX ACLs and mandatory access control are not used by the package manager.

An app's name is both its Unix user name and its folder and file name on ext4, so it must match `[a-z_][a-z0-9_-]*` and be at most 32 bytes. Names containing `/`, `.`, upper case, spaces or control characters are refused before any account or file is created.

## On-disk layout

| Path | Owner, group, mode | Purpose |
| --- | --- | --- |
| `/data` | `root:root`, `0711` if created; safe existing modes preserved | Root-managed data root; must not be group/world writable. |
| `/data/app_progs` | `root:root`, `0700` | Root-only package store. |
| `/data/app_progs/.locks` | `root:root`, `0700` | Per-app locks serialize installation and each start's verification, extraction, and launch. |
| `/data/app_progs/<app>.zip` | `root:root`, `0600` | Trusted signed package archive. |
| `/data/app` | `root:root`, `0711` | Traversal-only parent. |
| `/data/app/<app>` | `root:<app>`, `0710` | Protected app parent; the app can traverse but cannot list or replace its entries. |
| `/data/app/<app>/data` | `<app-UID>:root`, `0700` | Persistent app-private writable data; group and other have no permissions. |
| `/run` | `root:root`, `0755` tmpfs | Init-managed volatile filesystem; must be a real directory/mountpoint, not an app-owned symlink. |
| `/run/app` | `root:root`, `0711` | Created and secured by init at boot; `urpkg start` only validates it. |
| `/run/app/<user-app>` and payload entries | `root:<app>`, `0550` | Freshly verified user-app code; app's private group gets read/execute only. |
| `/run/app/<system-app>` and payload entries | `root:root`, `0550` | Freshly verified system-app code; GID 0 gets read/execute only. |

App processes always run under their own non-root UID and private primary group. A user app additionally has GID 1000; a system app additionally has GID 0. These supplementary groups provide only the access granted by ordinary group permission bits—not root's DAC bypass. The runtime trees are owned by root, so neither class can chmod or write its verified payload. The root-owned `/run/app` parent is also not writable by apps, preventing replacement of a top-level runtime entry. If `/data` is absent, the package manager creates it as root:root mode `0711`; an existing `/data` must be root-owned and not writable by group or others, and its group/mode are preserved so mounted data filesystems are not unexpectedly changed. Persistent data is stored separately at `/data/app/<app>/data` and is created with no group or other permissions.

## Package lifecycle and process start

`urpkg install <package.zip>` verifies the signed package, stores the root-owned archive at `/data/app_progs/<name>.zip`, creates the app account, creates its private data home, and sets up persistent package-store permissions. It does not extract package code into persistent storage.

The init system removes any stale `/run` symlink itself, creates a real mountpoint, mounts `/run` as a root-owned tmpfs, and creates `/run/app` as `root:root 0711` during boot. `urpkg start` does not create or chmod `/run/app`; it refuses to start if this init-managed directory is missing or has unsafe ownership/mode.

`urpkg start <name>` takes the per-app lock, opens the root-owned archive without following symlinks, verifies the signature and package metadata through that pinned file descriptor, then extracts the signed payload into a fresh hidden sibling under `/run/app`. Each payload byte is checked against its signed digest while being written. Once the full extract succeeds, it is atomically published as `/run/app/<name>` and the manifest entry is launched from that directory. The canonical manifest entry prefix is `apps/`; the part after that prefix maps to the payload root under `/run/app/<name>`. The legacy `system_cache/app/` prefix remains accepted for old packages. Start validates persistent directory and lock permissions but does not create or repair them; use install to set those up.

`urpkg stop <name>` ends all of the app's processes (SIGTERM, then SIGKILL after the grace period or at once with `--force`), `urpkg update <source>` replaces the trusted archive with a newer version from the same publisher key after stopping the app, and `urpkg uninstall <name>` stops the app and removes its account, runtime tree, trusted archive, data home and lock. See [Package manager](PACKAGE-MANAGER.md#stop-update-and-uninstall) for the details.

A failed signature check or extraction never launches the package and leaves the previous complete runtime tree intact. The next successful `start` replaces that tree with a new extraction from the verified archive. `/run` is normally volatile, so runtime trees are naturally cleared on reboot; the data home is persistent.

Installation configures the persistent package store, lock files, app parent, and private data home. At runtime, `urpkg start` validates those persistent permissions and the init-created `/run/app` parent; it does not create or repair them. It does create and permission the app-specific staging/payload tree as part of extracting the verified archive into volatile storage.

Each app process is started by the root `urpkg` process in a forked child that:

1. (`--root` staging only) changes root to the staging tree;
2. sets supplementary groups to exactly `{app-private-GID, 1000}` for user apps or `{app-private-GID, 0}` for system apps (deduplicated if equal), then sets the primary GID and app UID;
3. checks that `setuid(0)` now fails;
4. sets `no_new_privs`, so setuid/setgid binaries and file capabilities cannot raise its privilege again;
5. enters the app's data home, sets `umask 0077`, clears the inherited environment to `PATH=/urados/bin/user`, `HOME`, `USER` and `LANG`, and execs the verified entry under `/run/app/<name>`. A `.pyz` (PyApp) entry is exec'd as `<device python> -I -B /run/app/<name>/<entry>.pyz`. The device Python path must be absolute; its actual executability is determined by the confined `execve`. Ownership and mode are not inspected because the Urados root filesystem is protected by dm-verity.

The UID/GID drop and `no_new_privs` are the privilege boundary.

## System apps use the same confinement model

A system app (`<system>true</system>` in its signed manifest, installed with `urpkg install --system`) uses its own non-root UID and private primary group, plus supplementary GID 0. Its runtime code is extracted as `root:root 0550`, so GID 0 grants it read/execute but not permission to change its own code. It can read or write other root-group files only when their group permission bits allow that operation; it does not gain root's ability to bypass DAC and cannot read owner-only files by virtue of GID 0. System apps also use the separate system CA roots in `/etc/urados/system-keys/` and receive the broader system command PATH. See [Package manager and developer tools](PACKAGE-MANAGER.md#system-apps) for the publishing and install steps.

The rest of this document describes user apps only.

## Permission-model limits

The runtime tree is root-owned (`root:<app-private-GID> 0550` for user apps and `root:root 0550` for system apps). Apps can read and execute their verified payload but cannot write it or change its permissions; every successful `start` still verifies and freshly extracts the signed package before execution. The app owns its `data/` directory and can change its own mode, so the owner is trusted not to expose its own persistent data to other local users.

The app also owns its `data/` directory and can change its own mode. The directory starts at `0700` with no group/other permissions, but an app that deliberately chmods its data home or files can expose them to other local users subject to parent traversal permissions. Ownership-based privacy is the default; the owner is trusted with its own data.

Other limitations of the UNIX-only model:

- **Data execution is not blocked.** An app can write a program into its own data home and execute it unless the filesystem is separately mounted `noexec`. Interpreted scripts can still be run by a trusted interpreter.
- **Same-UID isolation is not provided.** Two processes of the same app share its UID and can access that app's runtime and data.
- **No MAC policy is used.** There is no SELinux/AppArmor policy confining path access beyond normal UNIX permissions.

The `--root DIR` staging mode is not a security boundary. It uses a plain chroot for tests and development only.

## Migration and verification

Existing installations that used the old persistent `system_cache` directories or ACL-based data homes need migration. Keep the root-protected archive at `/data/app_progs/<app>.zip`, recreate `/data/app/<app>/data` as owned by that app UID with group 0 and mode `0700`, and remove obsolete `system_cache` trees after verifying that any app-created files which must persist are backed up. Reboot or clear old runtime entries under `/run/app` after upgrading. Existing SELinux mappings (`<name>_u`) or shared-group records also need manual cleanup; ensure every app account has a dedicated primary group with the same name. `urpkg` does not migrate old ACLs or SELinux records automatically.

Run `make test` for certificate and filesystem end-to-end coverage. The end-to-end suite needs passwordless `sudo`. On the target, verify `/run` is volatile, each app runs as its own non-root UID and private primary group, user apps have supplementary GID 1000, system apps have supplementary GID 0, runtime trees are root-owned mode `0550`, private data homes are app-UID-owned mode `0700`, and other apps cannot access private data by default. GID 1000 and GID 0 grant only the access allowed by group mode bits. Passing staged tests does not prove the host's account, mount, or filesystem configuration.
