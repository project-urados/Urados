# sys-fw-manager firmware search path

Linux drivers request firmware through `request_firmware()`. The kernel
searches its firmware loader's path list in order: the custom path from the
`firmware_class.path` module parameter first, then the built-in directories
such as `/lib/firmware`. The kernel does this search itself. It does not
read firmware through a user-space helper, and the kernel accepts only one
custom path.

On Urados, device firmware lives under `/data/system/lib/firmware`. The
`sys-fw-manager` tool points the kernel at that location, or at several
locations in priority order, and does so before device drivers probe.

## How it works

1. Read `/urados/etc/sys-fw-manager.conf`. Each `path = DIRECTORY` line adds
   one search tree. Trees are listed highest priority first.
2. If there is one tree, write its path to
   `/sys/module/firmware_class/parameters/path`.
3. If there are several trees, build a generation directory under
   `/run/sys-fw-manager/` containing symbolic links to every regular file in
   the trees. The first tree wins for each file name, and directories are
   merged. Point the kernel at that directory.
4. Write the value with `write(2)`, read it back, and fail unless the kernel
   reports the same value. The kernel limits this value to 255 bytes plus NUL.
5. Remove older generations. The kernel is switched to the new generation
   before that happens, so it never sees a partly built tree.

Because the merged directory is made of symbolic links, later edits to the
source files are visible to the kernel without a rebuild. Symbolic links to
directories are not followed. Dangling links are skipped. Each skip prints a
warning.

## Configuration

The file is `/urados/etc/sys-fw-manager.conf`:

```text
# Highest priority first. First match wins.
path = /data/system/lib/firmware
path = /usr/share/vendor-firmware
```

Rules:

- Each entry must be an absolute directory that exists at run time.
- `.` and `..` components, control characters, and paths longer than 255 bytes
  are rejected. Trailing slashes are removed before comparison.
- Duplicate entries are rejected.
- At most 16 entries are allowed.
- Blank lines and lines starting with `#` are ignored.
- A missing file selects the single default tree,
  `/data/system/lib/firmware`, and prints a notice.

An example with a single tree is in `sys-fw-manager/examples/sys-fw-manager.conf`.

## Running

```sh
sys-fw-manager              # apply the configuration
sys-fw-manager -n           # validate and print the search order; change nothing
sys-fw-manager -c FILE      # use another configuration file
sys-fw-manager -p PARAM     # use another firmware_class.path parameter file
sys-fw-manager -r DIR       # use another directory for merged trees
```

Exit status is 0 on success, 1 when the kernel or the filesystem fails, and 2
for a usage or configuration error.

Run it at boot after `/data` and `/run` are mounted, and before the drivers
that need firmware load. Built-in drivers probe during kernel init, before
any user space runs. Those drivers look in the default path. If a built-in
driver needs firmware from the custom path, the kernel command line must set
`firmware_class.path=` as well, because the module parameter is not available
that early. Modules loaded later will see the path once sys-fw-manager has run.

The tool needs write access to the `firmware_class.path` parameter, so it runs
as root. It does not write anywhere else except the run directory.

## Build and test

```sh
make -C sys-fw-manager        # build build/sys-fw-manager
make -C sys-fw-manager test   # run the unprivileged test suite
make sys-fw-manager           # from the repository root
```

The tests use `sys-fw-manager/.test-tmp/`, and replace the kernel parameter
with a regular file. They do not touch `/urados`, `/data`, or sysfs.
Passing the tests does not prove the behaviour on a device. On the target,
confirm `cat /sys/module/firmware_class/parameters/path` after boot, and that a
driver loads firmware that exists only in a non-default tree.
