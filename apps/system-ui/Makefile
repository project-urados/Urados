CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -fPIC
CPPFLAGS += -Iinclude
LDFLAGS ?=
PKG_CONFIG ?= pkg-config
# Render backend: CPU composition and DRM/KMS dumb-buffer scanout.
RENDER_CFLAGS := $(shell $(PKG_CONFIG) --cflags libdrm 2>/dev/null)
RENDER_LIBS := -ldrm
LIB = lib/liburados_compositor.so
RENDER_LIB = lib/liburados_render.so
VULKAN_LIB = lib/liburados_vulkan.so

all: $(LIB) $(RENDER_LIB) $(VULKAN_LIB)

$(LIB): src/ur_compositor.c include/ur_compositor.h | lib
	$(CC) $(CPPFLAGS) $(CFLAGS) -shared -o $@ src/ur_compositor.c $(LDFLAGS) -lm

$(RENDER_LIB): src/ur_render.c include/ur_render.h | lib
	$(CC) $(CPPFLAGS) $(RENDER_CFLAGS) $(CFLAGS) -shared -o $@ src/ur_render.c \
		$(LDFLAGS) -Wl,--as-needed $(RENDER_LIBS) -lm

$(VULKAN_LIB): src/ur_vulkan.c include/ur_vulkan.h | lib
	$(CC) $(CPPFLAGS) $(CFLAGS) -shared -o $@ src/ur_vulkan.c $(LDFLAGS) -ldl

lib:
	mkdir -p $@

test: all
	PYTHONPATH=py python3 -m unittest discover -s tests -v

clean:
	rm -f $(LIB) $(RENDER_LIB) $(VULKAN_LIB)

.PHONY: all test clean
