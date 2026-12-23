# Urados SELinux base policy

Standalone SELinux policy module (`urados.te`) for Urados apps. It encodes
the app isolation rules for user apps and system apps. It is not a complete
base policy. Urados has no refpolicy tree, so every external type it needs
is declared in the `require` block.

## Files

| File | Purpose |
| --- | --- |
| `urados.te` | Policy module. Fixed types, shared rules, invariants, and a generated per-app slot section. |
| `urados.fc` | File contexts for the fixed Urados trees. |
| `tools/gen_slots.py` | Generates the slot section of `urados.te` (between the BEGIN/END markers). |
| `tools/verify_policy.py` | Checks a compiled binary policy against the access rules below. |
| `Makefile` | Build, verify, install. |

## Build and verify

Requires `checkpolicy`, `policycoreutils` (`semodule_package`), `semodule-utils`
(`semodule_link`, `semodule_expand`), and `setools` (Python) on the build host.

```sh
make -C selinux check          # regenerate check + compile (MLS)
make -C selinux refbase        # unpack the reference base modules into build/refbase
make -C selinux verify         # link against the base, expand, run verify_policy.py
sudo make -C selinux install   # semodule -i urados.pp on an SELinux target
sudo make -C selinux relabel   # restorecon the fixed trees (never /run/app or /data/app recursively)
```

The module is compiled with `checkmodule -M` because the reference base is
MLS. `make verify` links against the base; `neverallow` rules are checked at
link and expand time, so a forbidden grant fails the build. The verifier
currently passes 5,284 checks across 32 user slots and 8 system slots.

## Model

Each installed app is assigned one **slot**. A slot is a fixed set of types:

| User app slot NN | System app slot NN | Meaning |
| --- | --- | --- |
| `urados_app_NN_t` | `urados_sysapp_NN_t` | Process domain. |
| `urados_app_code_NN_t` | `urados_sysapp_code_NN_t` | Extracted payload. |
| `urados_app_exec_NN_t` | `urados_sysapp_exec_NN_t` | Manifest entrypoint. |
| `urados_app_data_NN_t` | `urados_sysapp_data_NN_t` | `/data/app/<app>/data`. |

There are 32 user slots and 8 system slots. Change the counts in
`tools/gen_slots.py` and run `make check`.

### User app NN

- Executes only its own entrypoint and payload, and the shared user binaries
  in `urados_user_bin_t` (`/urados/bin/user`). Libraries are mapped as code,
  never run as programs.
- Reads its own payload. Never writes, creates, renames, or relabels its own
  payload or entrypoint.
- Reads and writes its own data. Never executes its data.
- Has no access to any other slot's payload or data, to the trust roots
  (`urados_keys_t`, `urados_system_keys_t`), to the package store and locks,
  or to `/run/app` and `/data/app` (traverse only).

### System app NN

- Runs as root. Executes its own entrypoint, payload, and data, plus the
  system and user binaries and the libraries.
- Modifies any labelled file, including other apps' payloads and data.
- Can never write, create, or relabel its own payload or entrypoint, and can
  never change the `/run/app` parent.
- Cannot execute any other slot's payload, entrypoint, or data.

### Fail-closed defaults

Payloads and data that have not been assigned a slot are labelled
`urados_unassigned_code_t` and `urados_unassigned_data_t`. No app domain has
rules on them, so an unassigned payload cannot execute.

## Labelling contract (urpkg must implement this)

The policy grants nothing until `urpkg` labels objects. `urados.fc` labels
only the fixed parents, and a blanket `restorecon -R /run/app` or
`/data/app` would reset slot labels, so it must not be run.

1. On `urpkg start`, create the app's payload files under `/run/app/<app>`
   with the slot's `urados_app_code_NN_t` or `urados_sysapp_code_NN_t`,
   using `setfscreatecon()` before creation.
2. Relabel the manifest entry to the slot's `*_exec_NN_t` type. Without this,
   `urpkg_t` does not transition into the app domain.
3. On install, label `/data/app/<app>/data` with the slot's data type.
4. Pick a slot per app. Keep the mapping stable across starts, and free the
   slot on uninstall.

`urpkg_t` has the `relabelto` and `setfscreate` permissions needed for these
steps. This is not yet implemented in the C code.

## Known limits and decisions

- **System apps can write the SELinux policy store.** `security_t` and
  `policy_config_t` are writable by every system-app slot, which follows the
  rule "modify any file except its own code". A system app could load a
  different policy and remove these rules. Narrowing this is a policy
  decision, not a code change. It needs the owner's call.
- **Only the slot types are per-app.** Shared utilities and libraries are
  shared. Other system apps' payloads are writable by a system app, which is
  the rule as written.
- **The shared `urpkg_t` is broad.** It keeps root capabilities and can write
  every slot's payload and data during labelling and extraction.
- **No network policy for apps and no `usysctl` / `sys-fw-manager` domains.**
  HTTPS install needs a grant that is not in this module yet.
- **Base types are assumed.** The module expects a base policy that provides
  the types listed in the `require` block. Linking was tested against the
  Ubuntu reference base (MLS).
- **Socket `open` is not in the reference base**, so socket rules omit it.
- **The verifier checks the grants it lists.** It does not prove the full
  policy. Compile-time `neverallow` rules and the labelling contract are the
  rest of the guarantee.
- **Interpreted scripts** in a payload are run by a trusted interpreter,
  which can read them. Only the payload's read-only label and the entrypoint
  check protect integrity.
- **Not tested on a live SELinux host.** Verification is compile, link,
  expand, and binary-policy queries. Loading the policy on a device is still
  to do.
