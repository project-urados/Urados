# Urados System UI compositor core

The frame-planning core is C (`liburados_compositor.so`); Python 3.15 is the small PyApp entry point and `ctypes` API layer. The C library owns submitted surface metadata, stable z-ordering, transformed bounds, and per-frame assignment to a compatible hardware plane, GPU fallback, or unavailable path. The Python wrapper keeps the surface API convenient and serializes calls to the native instance.

System UI also contains a GPU renderer (`liburados_render.so`, see [Rendering](#rendering)). Clients upload pixels with `texture_upload`, and `present` composites every submitted surface bottom-to-top through OpenGL ES 2.0 (EGL on Mesa). It scans out through DRM/KMS when a connected display is found, or renders offscreen for screenshots. Buffers are copied into GPU textures rather than imported as DMA-BUFs, and hardware overlay planes are planned but not yet committed.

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
unauthenticated control API to the network. To reach it from other machines,
pass `--host 0.0.0.0` (see the warning in the next section). Check the service with
`/urados/local/bin/usysctl status system-ui`; stdout and stderr are written to
`/run/system-ui.log`. `usysctl`'s own socket is `/run/usysctl/usysctl.sock`.

This makes the compositor process persistent and supervised; it does not yet
create a visible desktop. The service can draw surfaces, but a usable GUI
still needs zero-copy buffer import (DMA-BUF), hardware overlay commits, input
handling, and recovery from display commit failures.

## Prototype IPC API

The entry point runs a newline-delimited JSON control service. By default it
listens on `127.0.0.1:3264`; you can also enable a Unix-domain socket or use it
instead of TCP:

```sh
# TCP on every IPv4 interface (unauthenticated; only use on a trusted network)
python3 apps/system-ui/py/main.py --host 0.0.0.0 --port 3264

# Choose the GPU backend: auto (default), kms, offscreen, or none
python3 apps/system-ui/py/main.py --renderer kms --drm-device /dev/dri/card0
python3 apps/system-ui/py/main.py --renderer offscreen --size 1280x720

# Unix socket only; parent directories are created and the socket is chmod 0660
python3 apps/system-ui/py/main.py --no-tcp --unix-socket /run/urados/system-ui.sock

# Listen on both transports
python3 apps/system-ui/py/main.py --unix-socket /run/urados/system-ui.sock
```

Each client sends one JSON object followed by `\n`, receives one JSON object
followed by `\n`, and then disconnects. Requests are limited to 64 KiB. Every
response includes `ok`; successful responses contain `result`, while errors
contain stable `error` and `message` fields.

Supported operations are `ping`, `status`, `submit`, `remove`, `list`, `plan`,
`display`, `texture_upload`, `texture_remove`, `present`, and `screenshot`.
For example:

```json
{"op":"submit","surface":{"surface_id":1,"buffer_handle":1001,"width":800,"height":600,"pixel_format":"XR24","z":0,"transform":{"x":0,"y":0,"scale_x":1,"scale_y":1,"rotation":0}}}
```

`list` returns submitted surface metadata in bottom-to-top order; `plan` also
includes the selected hardware/GPU/unavailable path and output bounds. The
Unix socket is local IPC with mode `0660`. The TCP protocol has no
authentication or encryption, so keep it bound to loopback unless a trusted
network boundary protects it. Anyone who can reach the TCP port can put
pixels on the screen, take screenshots, and change the layout.

Requests are limited to 64 KiB, except `texture_upload`, which may carry up to
32 MiB so that one request can hold a full frame.

## Rendering

Pixel data travels as base64 in `texture_upload`:

```json
{"op":"texture_upload","buffer_handle":1001,"width":2,"height":2,"pixel_format":"XR24","stride":8,"data_base64":"..."}
```

Pixel formats use DRM fourcc names: `XR24`/`AR24` store bytes B,G,R,X
(`ARGB8888`), and `XB24`/`AB24` store bytes R,G,B,X (`ABGR8888`). `X` formats
ignore the fourth byte. `stride` is optional and defaults to `width * 4`.
Uploading the same `buffer_handle` again replaces its pixels. `present`
composites all submitted surfaces and reports how many were drawn, how many
lacked a texture (`missing_texture`), and the paths used. `screenshot` returns
a PNG as base64 and works only with the offscreen backend.

`--renderer auto` tries DRM/KMS first and falls back to offscreen. With
`--renderer kms`, startup fails when no connected output is found. Without a
renderer (`--renderer none`), texture operations return `renderer_unavailable`.

The renderer needs EGL, GLES2, GBM and libdrm at build time and runtime
(Mesa). KMS needs read/write access to `/dev/dri/cardN`, and no other process
may hold DRM master: stop any other display server first. The offscreen
backend uses Mesa's surfaceless EGL platform and needs no display, so it runs
in headless CI.

To try it from a shell, with the service running:

```sh
python3 apps/system-ui/tools/draw_image.py                       # built-in test pattern
python3 apps/system-ui/tools/draw_image.py photo.ppm --x 100 --y 50 --rotation 90
python3 apps/system-ui/tools/draw_image.py --screenshot shot.png  # offscreen only
python3 apps/system-ui/tools/draw_image.py --remove               # clear one surface
```

`draw_image.py` reads binary PPM (`P6`). Convert other formats first, for
example `ffmpeg -i in.jpg photo.ppm`.

The control API does not yet separate clients: every connection shares one
compositor and one set of textures.

## Surface API

Python clients inside the System UI process use `Compositor.submit(Surface(...))`, `remove(surface_id)`, and `build_frame()`. A surface has numeric `surface_id` and opaque `buffer_handle`, dimensions, a four-character pixel format, z-order, alpha/opacity, and translation/scale/quarter-turn transform. `FramePlan.layers` is bottom-to-top; each `LayerDecision` contains the chosen path, plane ID (when hardware-assigned), and native-computed output bounds.

The exported C ABI is in `include/ur_compositor.h`. Hardware format lists are currently bounded to eight formats per plane, and the planner models format, rotation, scaling range, z range, and blending support. Real devices may have additional constraints.

The GPU renderer's C ABI is in `include/ur_render.h`. Its Python wrapper is `py/render.py`, and `py/display.py` connects the compositor plan to it.
