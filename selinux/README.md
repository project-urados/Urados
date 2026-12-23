# Urados SELinux base-policy skeleton

A quick, semi-functional starting point for SELinux on Urados. It defines
just enough policy to encode what `urpkg` already enforces with Unix
UIDs, modes, and `no_new_privs` today — see
[`docs/APP-SANDBOX.md`](../docs/APP-SANDBOX.md) and
[`docs/PACKAGE-MANAGER.md`](../docs/PACKAGE-MANAGER.md). It is not a
complete base policy and does not try to be one.

## Files

| File | Purpose |
| --- | --- |
| `urados.te` | The policy module: domains, file types, transitions, rules, neverallows. |
| `urados.fc` | File contexts for the Urados trees. |
| `Makefile` | `make` builds `urados.pp`; `make install` loads it with `semodule -i`. |
| `tools/` | Placeholder for future helpers (context assignment, per-app generation). |

Build and load on an SELinux-enabled target:

```sh
make -C selinux            # checkmodule + semodule_package -> urados.pp
sudo make -C selinux install   # semodule -i urados.pp
sudo make -C selinux relabel   # restorecon the Urados trees
```

## Model

Four domains:

| Domain | Who | Notes |
| --- | --- | --- |
| `uinit_t` | PID 1 (`uinit`) | Mounts `/run` tmpfs, creates `/run/app`, launches `urpkg`. |
| `urpkg_t` | Package manager (root) | Verifies, installs, extracts, starts/stops apps. Forks the child that drops UID, sets `no_new_privs`, execs the entrypoint. |
| `urados_app_t` | Every user app (own Unix UID, group `users`) | Confined. See rules below. |
| `urados_system_app_t` | System apps (root, signed under the separate system trust root, `install --system`) | Trusted root domain with one carve-out: it can never write its code dir. |

Plus `urdev_t` for the workstation developer tool (minimal grants;
tighten per-site if it ever runs on-device).

File types:

| Type | Path | Meaning |
| --- | --- | --- |
| `urados_code_t` | `/run/app/<app>/**` | Extracted, verified payload. Written only by `urpkg_t` at extraction time. |
| `urados_app_exec_t` | manifest entry (user app) | Entrypoint file for the `urpkg_t → urados_app_t` transition. |
| `urados_system_exec_t` | manifest entry (system app) | Entrypoint file for the `urpkg_t → urados_system_app_t` transition. |
| `urados_data_t` | `/data/app/<app>/data/**` | Persistent private data. |
| `urados_pkg_t` | `/data/app_progs/**` | Trusted signed archives (`<app>.zip`, `<app>.system.zip`). |
| `urados_pkg_lock_t` | `/data/app_progs/.locks/**` | Per-app install/start locks. |
| `urados_keys_t` | `/etc/urados/keys/**` | CA roots allowed to sign user apps. |
| `urados_system_keys_t` | `/etc/urados/system-keys/**` | CA roots allowed to sign system apps. Never interchangeable with the above. |
| `urados_run_t` | `/run/app` | Runtime parent. Apps may traverse it, never modify it. |
| `urados_appdir_t` | `/data/app`, `/data/app/<app>` | Data parents. Traverse-only for apps. |
| `urados_user_bin_t` | `/urados/bin/user/**` | Shared utilities on the user-app `PATH` (`/urados/bin/user`). |
| `urados_system_bin_t` | `/urados/bin/system/**` | Utilities on the system-app `PATH`. |

## Rules encoded

User apps (`urados_app_t`) — the sandbox:

- Execute **only** from their extracted code dir (`urados_code_t` /
  `urados_app_exec_t`). Executing from the data dir, shared utility
  directories, the package store, or any other non-payload type is a
  `neverallow`, not just an omitted allow. Shared libraries retain the
  `execute` permission required for executable mappings, but are not
  executable as programs (`execute_no_trans` / `entrypoint` are denied).
- Read/execute their code; **never write** it (neverallow on
  write/create/append/unlink/rename/setattr/relabel).
- Read/write/create in `urados_data_t`; the distinct UID and default
  `0700` modes limit that to the app's own data during normal operation.
- Traverse `/run/app` and `/data/app` parents; never list or modify them.
- No access to the package store, locks, or either key dir (neverallow).
- Read-only access to system libraries/config (`lib_t`, `etc_t`) and
  the usual devices (`null`, `zero`, `urandom`, `devpts`, …) needed to
  run at all.

System apps (`urados_system_app_t`) — trusted root components:

- Run as root in their own domain and may execute extracted code; system
  PATH directories are not executable by app domains. They may modify
  non-app filesystem objects, but cannot access app data, package archives
  or locks, extracted code, or the protected `/data/app` and `/run/app`
  parents.
- **Code is immutable to system apps:** write/create/append/unlink/rename/
  setattr/relabel of extracted code and its entrypoint are `neverallow`s.
  Because all package payloads currently share `urados_code_t`, this
  deliberately protects every app's code, not only the current system
  app's code.
- Current `urpkg` creates no system-app data home. The shared
  `urados_data_t` label is deliberately denied to system apps because it
  also labels user-app data. Per-app data labels are required before a
  system app can use its own data while remaining isolated from others.

Manager domains:

- `urpkg_t` is the only domain allowed to write the code dir (at
  extraction), the package store, and data homes; it may read both
  trust roots but write neither; it signals app processes for
  `stop`/`update`/`uninstall`.
- `uinit_t` may mount `/run`, create `/run/app`, and launch `urpkg`.
- The two trust roots are distinct types, mirroring urpkg's separate
  `--keys` / `--system-keys` directories: a user package verifies only
  against `urados_keys_t`, a system package only against
  `urados_system_keys_t`.

The `neverallow` block at the end of `urados.te` is deliberate: it makes
the code immutability, no-execution-from-data-for-user-apps, and
no-execution-from-shared-binaries invariants fail policy *compilation* if
a future edit tries to punch through them, instead of silently shipping
a hole.

## Standalone module — assumed base types

Urados has no base policy yet, so this module is written as a
standalone loadable module (`checkmodule`/`semodule_package`, no
refpolicy build tree). Every external type and the standard `file_type`
attribute it references are declared in the `require` block of
`urados.te` and must be provided by the minimal base policy Urados
eventually ships:

`kernel_t`, `root_t`, `etc_t`, `usr_t`, `lib_t`, `bin_t`, `var_t`,
`user_home_t`, `tmpfs_t`, `proc_t`, `sysfs_t`, `device_t`,
`null_device_t`, `zero_device_t`, `random_device_t`,
`urandom_device_t`, `devpts_t`, `console_device_t`, `tty_device_t`,
`unconfined_t`.

If/when Urados adopts refpolicy (or a distro base policy), the
`require` block and the hand-written grants should be converted to
interfaces/macros — that is expected future work, not done here.

## urpkg integration TODOs

Policy alone does not confine anything until `urpkg` cooperates.
In rough order:

1. **Entrypoint labelling (required for the transitions).**
   `urados.fc` labels all of `/run/app/<app>/**` as `urados_code_t`.
   After extraction in `urpkg start`, relabel the manifest entry to
   `urados_app_exec_t` (user app) or `urados_system_exec_t` (system
   app) — e.g. `security.selinux` `setxattr` via libselinux
   `security_context_t` + `lsetfilecon()`, or fork `restorecon` on
   that one file. Without this, `exec` stays in `urpkg_t`.
   Caveat: a later blanket `restorecon -R /run/app` resets the entry
   to `urados_code_t`; exclude the entrypoint or re-apply after.
2. **Context-aware creation.** Set the file-creation context
   (`setfscreatecon`) or rely on the `type_transition` rules already
   in `urados.te` (`urpkg_t` + `urados_run_t:dir → urados_code_t`,
   `urpkg_t` + `urados_appdir_t:dir → urados_data_t`). The `.fc`
   entries are the backstop for `restorecon`.
3. **HTTPS fetch.** `urpkg install https://…` needs network access
   (TCP connect, name resolution). This skeleton deliberately grants
   `urpkg_t` no network sockets; add a narrow grant (e.g. `tcp_socket`
   `name_connect` to `http_port_t`/`https_port_t` equivalents) when
   fetch-on-device is in scope.
4. **Boot-time labelling.** `/run` is a fresh tmpfs each boot; ensure
   `uinit` (running as `uinit_t`) creates `/run/app` with the right
   context — the `type_transition uinit_t tmpfs_t:dir urados_run_t`
   rule covers creation; `restorecon /run/app` at boot is a safe
   backstop.
5. **usysctl / sys-fw-manager.** Not covered here. They run as root
   supervisors outside the app model; give them domains
   (`usysctl_t`, `sys_fw_manager_t`) in a follow-up module once their
   on-device paths and socket/IPC needs are pinned down.
6. **Userspace object manager / D-Bus etc.** Not present in Urados
   today; skip until such a service exists.

## Known limits

- **The current single-domain/single-type policy does not yet enforce the
  full per-app rule for root system apps.** A system app can execute any
  payload file labelled `urados_code_t` that it can reach; root DAC
  privileges do not make that shared label app-specific. The policy now
  fails closed on shared `urados_data_t`, so system apps cannot access app
  data until per-app labels are implemented; package archives and locks
  remain inaccessible to every app domain. All extracted code is
  conservatively write-protected.
- **Per-app boundaries are not fully enforceable with the shared labels.**
  All user apps share `urados_app_t`, `urados_data_t`, and
  `urados_code_t`. Distinct Unix UIDs and default `0700`/`0570` modes
  isolate app data during normal operation, but an app can change its own
  mode bits. Since SELinux labels are shared, a malicious app could expose
  its data to another user-app domain by making it more permissive.
  System apps are denied the shared data type rather than granted access
  that would expose every app's data. Hard cross-app isolation for all
  apps, and own-data access for system apps, require per-app data types or
  equivalent MCS categories.
- **Exact per-app enforcement requires per-app labels and transitions.**
  Before claiming that a system app can execute only its own data, or
  that it may write other apps' code while never writing its own, generate
  unique per-app process/code/data/entrypoint types (or equivalent
  per-app MCS categories), label them during install/start, and transition
  into the matching process domain. This module intentionally remains a
  base policy and does not add package-manager integration or pretend its
  generic types provide that distinction. Until that exists, system apps
  cannot write any extracted package code, a conservative stronger rule.
- **Interpreted scripts.** An interpreter packaged in an app's code dir
  can interpret any script the process can read. User apps cannot
  directly execute files from the data dir; the code dir being
  read-only to the app is the protection for payload integrity.
- **System apps are trusted root code.** Policy denies them access to app
  data and package archives under the current shared labeling, and denies
  writes to extracted code. Anyone holding a system CA key can publish
  code that runs as root — keep that key offline, as
  `docs/PACKAGE-MANAGER.md` already warns.
- **No MLS/MCS, no network policy for apps, no capability tightening**
  beyond what the domains need to function. `urpkg_t` and
  `urados_system_app_t` both carry broad root capabilities in this
  skeleton; trim once the launcher is pinned down.

## Verification

```sh
make -C selinux            # builds urados.mod + urados.pp
# On an SELinux-enabled host with setools:
make -C selinux check      # semodule -l + sample sesearch output
```

To audit the invariants in the compiled module without loading it:

```sh
seinfo urados.pp -x -t urados_app_t
sesearch --allow -s urados_app_t -t urados_code_t -c file -p write   # expect: no rules
sesearch --allow -s urados_system_app_t -t urados_code_t -c file -p write  # expect: no rules
sesearch --allow -s urados_app_t -t urados_data_t -c file -p execute # expect: no rules
```
