# Package manager and developer tools

The package-manager component is in `pkg_mgr/` and produces two binaries:

- `urdev` runs on a publisher or developer workstation. It creates projects, validates manifests, creates keys and CSRs, and signs packages.
- `urpkg` runs with administrator privileges on a device. It verifies, installs, and starts signed packages.
- `pyappc` is a C-only build-system compiler for Python 3 applications. It packs the application modules as source into a `.pyz` zipapp and invokes `urdev pack` for signing.

The package format is an APK/JAR-style ZIP with SHA-256 metadata. See [X.509 package signing](CODE-SIGNING.md) for certificate policy and CA operations.

![Package manager lifecycle](images/flow.png)

## Build

From the repository root:

```sh
make pkg_mgr
```

The binaries are written to `pkg_mgr/build/`. For dependencies, tests, installation, and static Uinit linking, see [Building Urados](BUILD.md).

## Create a project

Create a skeleton project with a safe application name:

```sh
urdev init ./my-app my-app 1.0.0
```

The generated project contains `manifest.xml` and an `app/` directory. Put the application entry point and payload files below `app/`. Application names must match `[a-z_][a-z0-9_-]*` and be no longer than 32 bytes.

Validate the project before signing:

```sh
urdev check ./my-app
```

The check validates the manifest and entry path without creating an install or device state.

## Create publisher credentials

Generate a private key locally. Keep it secret and do not copy it to the device or CA host:

```sh
urdev keygen company-private.pem company-public.pem
```

By default the private key is encrypted. For a development-only key without a passphrase:

```sh
urdev keygen company-private.pem company-public.pem --no-passphrase
```

Create a CSR and send only the CSR to the certificate authority:

```sh
urdev csr company-private.pem company.csr \
  --country US \
  --organization "Example Company" \
  --common-name "Example Publisher" \
  --email developer@example.com
```

The signing certificate must be a publisher leaf with `digitalSignature` key usage and `codeSigning` extended key usage. The package contains the publisher leaf followed by any intermediate certificates; it does not contain the trusted root.

## Build a signed package

Concatenate the leaf certificate first, followed by any intermediate certificates:

```sh
cat company-signing.crt issuing-intermediate.crt > company-chain.pem
```

Create the signed package:

```sh
urdev pack ./my-app my-app-1.0.0.zip \
  --key company-private.pem \
  --cert company-chain.pem
```

The package contains:

```text
manifest.xml
SIGNER_CERTS.pem
META-INF/MANIFEST.MF
META-INF/CERT.SF
META-INF/CERT.SIG
app/...
```

The private key is never copied into the ZIP. `META-INF/MANIFEST.MF` hashes the package content, `CERT.SF` signs the manifest metadata, and `CERT.SIG` contains the publisher signature over `CERT.SF`.

## Build a PyApp

`pyappc` is intended for build systems such as Debian or Ubuntu. The compiler
is implemented in C; it invokes Python 3 only during the build to assemble
zipapps, and invokes `urdev pack` to perform the existing package signing
operation. It can also invoke a C compiler to build native shared libraries
declared in `Appconfig`. Private signing material is supplied by path and is
never copied into the staged application.

A PyApp source tree has this layout:

```text
my-python-app/
├── py/                 # main.py and Python application modules
├── lib/                # optional bundled libraries (Python modules and .so files)
├── resources/          # optional non-Python application data
└── signing/            # optional build notes/configuration; never packaged
```

`pyappc` reads rules from `Appconfig` by default (with `pyapp.conf` retained
as a compatibility fallback), for example
`TestFile.pyz=src/test/*`. Appconfig files can include other Appconfig files
with `include=path/to/other.appconfig`; includes are resolved relative to the
file containing the directive and processed depth-first in declaration order.
Include cycles are rejected. Each `.pyz` rule creates a compressed executable zipapp
containing the `.py` source files; `__main__.py` or `main.py` is used as the
archive entry point. No `.pyc` bytecode is shipped, so the package does not
depend on the device Python's magic number or version. The source tree's `lib/` directory is copied beside the
archives in the package payload, and is made available to the archive at
runtime. The first `.pyz` rule is the package entry, with a manifest entry such
as `apps/TestFile.pyz`. No `start.sh` or Python source files are generated.

Native libraries can be compiled directly by `pyappc`, without a Makefile.
Declare one or more libraries in `Appconfig`; source and include paths are
relative to the Appconfig file that contains the declaration:

```text
native-lib=libhelper.so:native/helper.c,native/other.c
native-include=include
native-cflags=-std=c11 -O2
native-ldflags=-lm
```

`native-lib` compiles the listed C files as a position-independent shared
object and writes it into the package's `lib/` directory, where the PyApp
bootstrap makes it available to `ctypes`. The compiler defaults to `cc`; set
`CC` to select another compiler. For cross-builds, use a compiler and flags
that target the device CPU, libc, and ABI—the build host's default output may
not run on the device. `native-cflags` and `native-ldflags` are shell-like
argument lists parsed without a shell. `pyappc` does not bundle a C compiler or
Python runtime into the package.

```sh
make pyapp
pyapp/build/pyappc build ./my-python-app my-python-app-1.0.0.zip \
  --name my-python-app --version 1.0.0 \
  --key company-private.pem --cert company-chain.pem \
  --urdev pkg_mgr/build/urdev
```

The output is an ordinary signed Urados package and is installed and confined
by `urpkg` like any other user app. The compiler does not build or bundle a
Python interpreter. A `.pyz` manifest entry is not executed directly: `urpkg start`
runs it with the device's Python 3 interpreter:

```text
<device python> -I -B /run/app/<name>/<Entry>.pyz [args...]
```

`-I` isolates the interpreter from `PYTHON*` variables and the user site, and
`-B` stops it from writing bytecode into the read-only runtime tree. The
interpreter is chosen by the device administrator with `urpkg --python PATH`
and defaults to `/urados/bin/python3`. It must be an absolute path. `urpkg`
executes it after dropping to the app account; missing or unusable paths fail at
the actual `execve`. Ownership and mode are not inspected because the Urados
root filesystem is protected by dm-verity. A `#!` line inside the `.pyz` is publisher
data and is never used to pick an interpreter. `urdev check` and `urdev pack`
reject a `.pyz` entry that is not a Python zipapp with a `__main__.py` (or
legacy `__main__.pyc`) entry point. The `--runtime-python` option of `pyappc` only writes
a `#!` line into the `.pyz`, which `urpkg` ignores. Use `urpkg --python` to select
the interpreter. The complete SQLite3/ctypes PyApp source project is in
`apps/sqlite-ctypes/`.

## Configure device trust

The device administrator installs only public, self-signed CA roots in the trust directory:

```sh
sudo install -d -m 0755 /etc/urados/keys
sudo install -m 0644 urados-root.crt /etc/urados/keys/urados-root.crt
```

Each `.crt` file must contain one complete PEM-encoded self-signed CA certificate with `CA:TRUE` and `keyCertSign`. Do not install the CA private key. There is no unsigned-package or raw-public-key compatibility mode.

## Verify, install, and start

Verify a package before changing device state:

```sh
urpkg verify my-app-1.0.0.zip
```

Install from a local path or HTTP(S) URL:

```sh
sudo urpkg install my-app-1.0.0.zip
sudo urpkg install https://example.invalid/releases/my-app-1.0.0.zip
```

Start an installed application and pass arguments after the application name:

```sh
sudo urpkg start my-app -- hello world
```

`urpkg install` verifies and stores the signed archive, creates a dedicated user and primary group named after the app, and creates its private data home. At launch, user apps receive supplementary GID 1000; system apps receive supplementary GID 0. It does not persist an extracted package-code tree. `urpkg start` verifies the root-owned archive again, extracts the payload into a fresh root-owned, read/execute-only tree under `/run/app/<name>`, atomically publishes it, drops privileges in the child process, sets `no_new_privs`, clears the inherited environment, and executes the manifest entry from that runtime tree. The canonical `apps/` prefix is mapped to the payload root under `/run/app/<name>`; `system_cache/app/` remains accepted for old packages.

## Command reference

### `urdev`

```text
urdev init   <dir> <name> [version]
urdev check  <dir>
urdev keygen <private.pem> <public.pem> [--no-passphrase]
urdev csr    <private.pem> <request.csr> [subject options]
urdev pack   <dir> <out.zip> --key FILE --cert CHAIN.pem
```

CSR subject options are `--common-name`, `--country`, `--state`, `--locality`, `--organization`, `--organizational-unit`, and `--email`. `--common-name` is required.

### `urpkg`

```text
urpkg [--root DIR] [--keys DIR] verify <package.zip>
urpkg [--root DIR] [--keys DIR] [--python PATH] install <source>
urpkg [--root DIR] [--keys DIR] [--python PATH] start <name> [args...]
urpkg [--root DIR] [--keys DIR] stop [--force] [--timeout SEC] <name>
urpkg [--root DIR] [--keys DIR] update [--force] [--timeout SEC] <source>
urpkg [--root DIR] [--keys DIR] uninstall [--force] [--timeout SEC] <name>
```

`--keys DIR` selects the administrator trust directory. By default it is `<root>/etc/urados/keys`. `--python PATH` selects the device Python 3 that runs `.pyz` (PyApp) entries; the default is `/urados/bin/python3`. `--root DIR` prefixes device paths and is intended for staged development and tests; it is not a security boundary.

System apps add two options: `--system-keys DIR` (default `<root>/etc/urados/system-keys`) and `--system` on `install`, `verify` and `update`:

```text
urpkg [--root DIR] [--keys DIR] [--system-keys DIR] install [--system] <source>
urpkg [--root DIR] [--keys DIR] [--system-keys DIR] verify [--system] <package.zip>
urpkg [--root DIR] [--keys DIR] [--system-keys DIR] update [--system] [--force] [--timeout SEC] <source>
```

## System apps

A system app is an administrator-approved app with a broader system command PATH and a separate system trust root. It runs under its own non-root UID and private primary group, plus supplementary GID 0, with a private data home, a root-owned non-writable runtime tree, and `no_new_privs`. GID 0 grants only access permitted by each file's group mode bits; it does not grant root's DAC bypass. A user app cannot become one, because all of the following must hold:

- **Signed manifest.** The package manifest contains `<system>true</system>`. The flag is part of the signed `manifest.xml`, so it cannot be added after signing.
- **Separate trust root.** A system package verifies only against `/etc/urados/system-keys/`. A user package verifies only against `/etc/urados/keys/`. A root that is trusted for user apps cannot produce a system app, and a system root cannot sign a user app.
- **Explicit admin consent.** `urpkg install --system` or `urpkg update --system` is required. A system package without `--system` is refused, and `--system` on a user package is refused.
- **No name collision.** A system app and a user app cannot share a name. Both kinds of app have a dedicated account, so a user app with the same name is refused.

Publish a system app the same way as a user app, but sign it with a publisher certificate issued under the system root, and set the flag in the manifest:

```xml
<package>
  <name>sysd</name>
  <version>1.0.0</version>
  <entry>apps/sysd</entry>
  <system>true</system>
</package>
```

Install it on the device, after installing the system root:

```sh
sudo install -d -m 0755 /etc/urados/system-keys
sudo install -m 0644 urados-system-root.crt /etc/urados/system-keys/urados-system-root.crt
sudo urpkg install --system sysd-1.0.0.zip
sudo urpkg start sysd -- hello
```

What differs from a user app:

- **Separate trust root and broader PATH.** The trusted archive is stored as `/data/app_progs/<name>.system.zip`, owned by `root:root` with mode `0600`. The environment includes `PATH=/urados/bin/system:/urados/bin/user:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin` and the marker `URADOS_SYSTEM_APP=<name>`.
- **Still confined.** The app gets a dedicated non-root user and private primary group named `<name>`, plus supplementary GID 0, a private `/data/app/<name>/data` home, a `root:root 0550` runtime tree, and `no_new_privs`. It can read/write root-group files only when their group mode bits allow it. It cannot modify its own verified runtime code, access owner-only files through GID 0, or regain root.
- **Same verification and runtime layout.** `start` verifies the archive through a pinned file descriptor, extracts it fresh into `/run/app/<name>`, and publishes it atomically, as for user apps. A failed verification never runs the entry.
- **Same lifecycle commands.** `stop`, `update --system` and `uninstall` take the per-app lock and operate on the app's dedicated UID. `update --system` accepts only a newer version from the same publisher key, and downgrades are refused.

A system app is trusted exactly as far as the system root that signed it. Anyone who holds a system CA key can publish code that runs with the broader system-app policy on every device that trusts that root, so keep that key offline. Install the system root only on devices that should run system apps. Keep `/etc/urados/system-keys/` administrator-controlled.

### Stop, update and uninstall

These three commands control an installed app's life cycle after `start`:

- `stop <name>` ends every process the app is running. It sends `SIGTERM` to each process that runs under the app's UID inside the target root, which includes detached children, and sends `SIGKILL` to any that remain after `--timeout SEC` (default 5, range 0-600). `--force` sends `SIGKILL` at once. The command returns once the app's per-app lock is free, so no `start` is still running. Stopping an app that is not running succeeds.
- `update <source>` replaces an installed app with a newer signed package. `<source>` is a local path or an http(s) URL. The new package is verified before anything is stopped. It must have the same app name, be signed by the same publisher key as the installed version (the SHA-256 of the signer's SubjectPublicKeyInfo, so a renewed certificate for the same key still matches), and have a strictly newer version. Versions compare with Debian-style ordering. Downgrades and re-installing the same version are refused. Once the checks pass, the app is stopped under the per-app lock, the trusted archive is replaced atomically, and the old runtime tree is removed. The account, private data and lock are kept. The next `start` extracts the new package.
- `uninstall <name>` stops the app and removes its account, runtime tree, trusted package, private data home and lock file, in that order. The account goes first so the app cannot run again during removal. Running `uninstall` again after an interruption finishes the removal, and removing an app that is not installed fails.

Both `stop` and `uninstall` signal only processes whose real UID belongs to the app account and that live inside the target root. They never signal root's processes. `update` and `uninstall` take the same per-app lock as `start` and `install`, so they never run alongside a start.

On the device (without `--root`), `urpkg` resolves existing users and groups through libc's reentrant account APIs, so configured NSS sources are honored rather than assuming `/etc/passwd` and `/etc/group` are the only providers. It invokes BusyBox `adduser` with BusyBox-compatible options and uses `deluser` for rollback. Staged `--root` runs read account records from the staging tree and use host shadow-utils with a prefix, because BusyBox applets do not support operating on a separate staged root. UID allocation is left to the system account utility rather than a package-manager UID range.

## On-device storage

After installation, the trusted archive is stored at:

```text
/data                       root-owned, not group/other-writable (created as 0711 if absent)
/data/app_progs/<name>.zip  root:root, mode 0600 (trusted archive)
/data/app_progs/.locks/     root-only per-app locks
/data/app/<name>/           root:<name>, mode 0710 (protected app parent)
/data/app/<name>/data/      app-UID:root, mode 0700 (persistent app data)
/run/app/<user-app>/        root:<app-private-GID>, mode 0550 (verified volatile payload)
/run/app/<system-app>/      root:root, mode 0550 (verified volatile payload)
```

The init system must mount `/run` as a root-owned tmpfs and create `/run/app` as `root:root 0711` during boot. `urpkg start` only validates that parent and will not create or change its permissions. Start also validates persistent package-store permissions but does not set them up; installation does that. The package archive is the source of truth for verification. Failed verification or extraction does not replace the previous complete runtime tree. Each app's runtime is root-owned mode `0550`: user apps can read/execute through their private primary group; system apps can read/execute through GID 0. Neither can chmod or write its runtime. GID 1000 and GID 0 grant only ordinary group-mode access, not root-equivalent access. See [App filesystem and execution model](APP-SANDBOX.md) for details and limits.

## Staged operation and testing

Use `--root` to exercise device paths under a staging directory:

```sh
make pkg_mgr
sudo -n pkg_mgr/build/urpkg --root "$PWD/pkg_mgr/build/test-root" \
  --keys "$PWD/pkg_mgr/build/test-root/etc/urados/keys" \
  verify my-app-1.0.0.zip
```

The staged mode is useful for tests, but a plain chroot-style path prefix is not a production security boundary. Run the repository test suite with:

```sh
make test
```

The end-to-end tests require passwordless `sudo`. Review the output and verify the target device separately; passing staged tests does not prove the host's account, mount, or filesystem configuration.
