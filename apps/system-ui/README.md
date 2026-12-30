# Urados System UI compositor core

The frame-planning core is C (`liburados_compositor.so`); Python 3.15 is the small PyApp entry point and `ctypes` API layer. The C library owns submitted surface metadata, stable z-ordering, transformed bounds, and per-frame assignment to a compatible hardware plane, GPU fallback, or unavailable path. The Python wrapper keeps the surface API convenient and serializes calls to the native instance.

The current buffer handle is an opaque integer, not a mapped pixel buffer or DMA-BUF implementation. There is no DRM/KMS device discovery, GPU rendering, or presentation loop. The prototype control API below runs inside the System UI process and manipulates compositor metadata only; a display backend must provide discovered `DisplayCapabilities`, validate/commit each frame plan, and handle failed commits.

## Build and test

Compile the native library and run the Python wrapper tests:

```sh
make -C apps/system-ui
make -C apps/system-ui test
python3 apps/system-ui/py/main.py
```

For local development, the Makefile can build the shared library for tests. For packaging, `apps/system-ui/Appconfig` tells `pyappc` to compile the C source directly into the staged `lib/` directory; no System UI Makefile invocation is needed.

```sh
make pkg_mgr pyapp
pyapp/build/pyappc build apps/system-ui system-ui-0.1.0.zip \
  --name system-ui --version 0.1.0 \
  --key publisher-private.pem --cert publisher-chain.pem \
  --urdev pkg_mgr/build/urdev --system
```

Set `CC` to a device-targeting cross-compiler when the build host and device architectures differ.

Install using the administrator-approved system-app flow in `docs/PACKAGE-MANAGER.md`:

```sh
sudo urpkg install --system system-ui-0.1.0.zip
```

## Always-on daemon integration

For a persistent service, run System UI under Urados' `usysctl` supervisor
rather than starting it in an interactive shell. The supervisor starts the
service at daemon startup and respawns it after unexpected exits. It applies a
crash-loop backoff and disables a service after repeated rapid failures, so a
broken build will not spin forever. The example Uinit `services.uinit` now
creates `/run/usysctl` and starts `usysctl daemon -f` during boot.

Install `apps/system-ui/examples/usysctl-system-ui.xml` as the active
`/data/system/etc/usysctl.d.xml` if you do not already have a `usysctl`
configuration. If you already have one, merge its `<service name="system-ui">`
element into the existing `<usysctl>` root instead of replacing the other
services. The example assumes the default install prefix `/urados/local`; edit
the `exec` path if the target uses another prefix. Install the configured file
before enabling the Uinit service unit:

```sh
sudo install -D -m 0644 apps/system-ui/examples/usysctl-system-ui.xml \
  /data/system/etc/usysctl.d.xml
sudo /urados/local/bin/usysctl daemon -f
```

For device boot, deploy the updated example
`init/examples/root/urados/etc/urados/init/hw/units/services.uinit` and ensure
the System UI package and `usysctl` configuration are installed. The service
listens on `127.0.0.1:3264`, so local apps can connect without exposing its
unauthenticated control API to the network. Check the service with
`/urados/local/bin/usysctl status system-ui`; stdout and stderr are written to
`/run/system-ui.log`. `usysctl`'s own socket is `/run/usysctl/usysctl.sock`.

This makes the compositor process persistent and supervised; it does not yet
create a visible desktop. The current implementation plans layers and serves
metadata only. A real stable GUI still needs display discovery, a renderer,
buffer import, frame presentation, input handling, and recovery from display
commit failures.

## Prototype IPC API

The entry point runs a newline-delimited JSON control service. By default it
listens on `127.0.0.1:3264`; you can also enable a Unix-domain socket or use it
instead of TCP:

```sh
# TCP on every IPv4 interface (unauthenticated; only use on a trusted network)
python3 apps/system-ui/py/main.py --host 0.0.0.0 --port 3264

# Unix socket only; parent directories are created and the socket is chmod 0660
python3 apps/system-ui/py/main.py --no-tcp --unix-socket /run/urados/system-ui.sock

# Listen on both transports
python3 apps/system-ui/py/main.py --unix-socket /run/urados/system-ui.sock
```

Each client sends one JSON object followed by `\n`, receives one JSON object
followed by `\n`, and then disconnects. Requests are limited to 64 KiB. Every
response includes `ok`; successful responses contain `result`, while errors
contain stable `error` and `message` fields.

Supported operations are `ping`, `status`, `submit`, `remove`, `list`, and
`plan`. For example:

```json
{"op":"submit","surface":{"surface_id":1,"buffer_handle":1001,"width":800,"height":600,"pixel_format":"XR24","z":0,"transform":{"x":0,"y":0,"scale_x":1,"scale_y":1,"rotation":0}}}
```

`list` returns submitted surface metadata in bottom-to-top order; `plan` also
includes the selected hardware/GPU/unavailable path and output bounds. The
Unix socket is local IPC with mode `0660`. The TCP protocol has no
authentication or encryption, so keep it bound to loopback unless a trusted
network boundary protects it. This is an early control API: buffer handles are
not imported, validated, or rendered, and there is no pixel-buffer transport
or DRM/KMS commit path yet.

## Surface API

Python clients inside the System UI process use `Compositor.submit(Surface(...))`, `remove(surface_id)`, and `build_frame()`. A surface has numeric `surface_id` and opaque `buffer_handle`, dimensions, a four-character pixel format, z-order, alpha/opacity, and translation/scale/quarter-turn transform. `FramePlan.layers` is bottom-to-top; each `LayerDecision` contains the chosen path, plane ID (when hardware-assigned), and native-computed output bounds.

The exported C ABI is in `include/ur_compositor.h`. Hardware format lists are currently bounded to eight formats per plane, and the planner models format, rotation, scaling range, z range, and blending support. Real devices may have additional constraints.
