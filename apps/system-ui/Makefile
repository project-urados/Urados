CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -fPIC
CPPFLAGS += -Iinclude
LDFLAGS ?=
PKG_CONFIG ?= pkg-config
# Render backend: EGL/GLES2 through Mesa, GBM and libdrm for KMS scanout.
RENDER_CFLAGS := $(shell $(PKG_CONFIG) --cflags libdrm gbm 2>/dev/null)
RENDER_LIBS := -lEGL -lGLESv2 -lgbm -ldrm
MESA_RUNPATH := -Wl,-rpath,'$$ORIGIN/mesa-runtime/lib'
MESA_PREFIX ?=
MESA_SOURCE ?=
MESA_VERSION ?=
MESA_NOTICES ?=
MESA_DRIVERS ?= iris
LIB = lib/liburados_compositor.so
RENDER_LIB = lib/liburados_render.so
VULKAN_LIB = lib/liburados_vulkan.so

all: $(LIB) $(RENDER_LIB) $(VULKAN_LIB)

$(LIB): src/ur_compositor.c include/ur_compositor.h | lib
	$(CC) $(CPPFLAGS) $(CFLAGS) -shared -o $@ src/ur_compositor.c $(LDFLAGS) -lm

$(RENDER_LIB): src/ur_render.c include/ur_render.h | lib
	$(CC) $(CPPFLAGS) $(RENDER_CFLAGS) $(CFLAGS) -shared -o $@ src/ur_render.c \
		$(LDFLAGS) -Wl,--as-needed $(RENDER_LIBS) -lm $(MESA_RUNPATH)

$(VULKAN_LIB): src/ur_vulkan.c include/ur_vulkan.h | lib
	$(CC) $(CPPFLAGS) $(CFLAGS) -shared -o $@ src/ur_vulkan.c $(LDFLAGS) -ldl

lib:
	mkdir -p $@

test: all
	PYTHONPATH=py python3 -m unittest discover -s tests -v

stage-mesa-runtime:
	@test -n "$(MESA_PREFIX)" || { echo "set MESA_PREFIX to an installed Mesa prefix" >&2; exit 2; }
	@test -n "$(MESA_SOURCE)" || { echo "set MESA_SOURCE to the matching Mesa source tree" >&2; exit 2; }
	@test -n "$(MESA_VERSION)" || { echo "set MESA_VERSION to the Mesa version string" >&2; exit 2; }
	@test -n "$(MESA_NOTICES)" || { echo "set MESA_NOTICES to a directory of dependency license notices" >&2; exit 2; }
	python3 tools/stage_mesa_runtime.py --prefix "$(MESA_PREFIX)" \
		--source "$(MESA_SOURCE)" --version "$(MESA_VERSION)" \
		--third-party-notices "$(MESA_NOTICES)" \
		--drivers "$(MESA_DRIVERS)"

clean:
	rm -f $(LIB) $(RENDER_LIB) $(VULKAN_LIB)

.PHONY: all test clean stage-mesa-runtime
