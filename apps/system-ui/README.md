# Urados System UI compositor core

The frame-planning core is C (`liburados_compositor.so`); Python 3.15 is the small PyApp entry point and `ctypes` API layer. The C library owns submitted surface metadata, stable z-ordering, transformed bounds, and per-frame assignment to a compatible hardware plane, GPU fallback, or unavailable path. The Python wrapper keeps the surface API convenient and serializes calls to the native instance.

The current buffer handle is an opaque integer, not a mapped pixel buffer or DMA-BUF implementation. There is no DRM/KMS device discovery, GPU rendering, presentation loop, or app-to-System-UI IPC yet. The shared library is intended to run inside the System UI process; client apps should submit buffers through a future constrained IPC/client API rather than receive unrestricted direct access to display hardware. A backend will provide discovered `DisplayCapabilities`, validate/commit the resulting frame plan, and handle failed commits.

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
sudo urpkg start system-ui
```

## Surface API

Python clients inside the System UI process use `Compositor.submit(Surface(...))`, `remove(surface_id)`, and `build_frame()`. A surface has numeric `surface_id` and opaque `buffer_handle`, dimensions, a four-character pixel format, z-order, alpha/opacity, and translation/scale/quarter-turn transform. `FramePlan.layers` is bottom-to-top; each `LayerDecision` contains the chosen path, plane ID (when hardware-assigned), and native-computed output bounds.

The exported C ABI is in `include/ur_compositor.h`. Hardware format lists are currently bounded to eight formats per plane, and the planner models format, rotation, scaling range, z range, and blending support. Real devices may have additional constraints.
