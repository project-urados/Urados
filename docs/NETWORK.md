# Uinit network stack (skeleton)

The `network/` component is an initial, deliberately non-functional scaffold for
network services that are started by Uinit:

- `uinit-netd` is the planned network manager. It does not enumerate devices,
  configure links, or set addresses or routes.
- `uinit-resolved` is the planned DNS resolver. It does not read resolver
  configuration, expose a resolver endpoint, or issue DNS queries.

Both commands support `--help` and `--version`. With no options, each prints a
clear not-implemented message and exits with status 78 (`EX_CONFIG`). They do
not alter host networking, open sockets, or require privileges. This behavior
is intentional: the binaries are interface placeholders, not usable daemons.

## Build and test

From the repository root:

```sh
make network
make -C network test
```

The binaries are written to `network/build/`. `make install PREFIX=/urados`
installs them into `/urados/bin/` (or use `DESTDIR` when staging an image).

## Uinit integration example

The example boot tree imports `units/network.uinit`, which uses optional
`spawn` statements for both commands. Optional startup means an unavailable
binary or a future startup error will not stop the rest of the example boot.
The current placeholders exit immediately with status 78; Uinit does not
restart them. A production image should not rely on these placeholders for
connectivity or name resolution.

Implementing the daemons will require defining their configuration format,
IPC/API boundaries, privilege model, lifecycle/restart policy, and supported
link and DNS behaviors. None of those interfaces are promised by this
skeleton.
