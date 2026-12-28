# uinit network stack: uinit-netd, uinit-resolved, uinit-wirelessd with an
# embedded hostap station engine, and the optional uinit-wlan-scan helper.
# See ../docs/NETWORK.md, ../docs/WIRELESS.md and THIRD-PARTY-LICENSES.md.

CC        ?= cc
AR        ?= ar
CFLAGS    ?= -O2 -g
PREFIX    ?= /usr/local
DESTDIR   ?=
PKG_CONFIG ?= pkg-config

CFLAGS += -std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE -Iinclude
BUILD  = build
BINS   = $(BUILD)/uinit-netd $(BUILD)/uinit-resolved $(BUILD)/uinit-wirelessd

# uinit-resolved uses OpenSSL libcrypto for DNSSEC verification.
CRYPTO_CFLAGS := $(shell $(PKG_CONFIG) --cflags libcrypto 2>/dev/null)
CRYPTO_LDLIBS := $(shell $(PKG_CONFIG) --libs libcrypto 2>/dev/null || echo -lcrypto)

# Existing vendored wpa_ctrl client (BSD-3-Clause) and Urados portability shim.
HOSTAP_CTRL_CFLAGS = -DCONFIG_CTRL_IFACE -DCONFIG_CTRL_IFACE_UNIX \
	-Ivendor/hostap/src/common -Ivendor/hostap/src/utils
HOSTAP_CTRL_HEADERS = vendor/hostap/src/common/wpa_ctrl.h \
	vendor/hostap/src/common/common.h vendor/hostap/src/utils/includes.h \
	vendor/hostap/src/utils/os.h

# Embedded upstream hostap source subset (BSD-only upstream revision).
HOSTAP_ROOT = vendor/hostap/embedded
HOSTAP_MAKE_DIR = $(HOSTAP_ROOT)/wpa_supplicant
HOSTAP_ARCHIVE = $(BUILD)/libhostap-embedded.a
HOSTAP_SOURCE_FILES := $(shell find $(HOSTAP_ROOT)/src $(HOSTAP_MAKE_DIR) \
	-type f \( -name '*.c' -o -name '*.h' -o -name '*.inc' -o -name '*.mak' \
	-o -name 'Makefile' -o -name '.config' -o -name 'build.rules' \) 2>/dev/null)
HOSTAP_NL_CFLAGS := $(shell $(PKG_CONFIG) --cflags libnl-genl-3.0 2>/dev/null)
HOSTAP_NL_LDLIBS := $(shell $(PKG_CONFIG) --libs libnl-genl-3.0 2>/dev/null)
HOSTAP_LDLIBS := $(HOSTAP_NL_LDLIBS) $(CRYPTO_LDLIBS) -lrt -pthread

# libnl is LGPL-2.1 and MUST stay a replaceable shared library in both the
# embedded wireless daemon and optional scan helper.
STATIC_LIBNL ?=
ifneq ($(STATIC_LIBNL),)
$(error STATIC_LIBNL is not supported: libnl (LGPL-2.1) must remain dynamically linked in uinit-wirelessd and uinit-wlan-scan)
endif

.PHONY: check-hostap-deps
check-hostap-deps:
	@$(PKG_CONFIG) --exists libnl-genl-3.0 libcrypto || { \
		echo "uinit-wirelessd build requires libnl-genl-3 and OpenSSL development headers/libraries (pkg-config packages libnl-genl-3.0 and libcrypto)" >&2; \
		exit 1; \
	}

# The scan helper is an optional separate frontend. Wirelessd itself always
# needs libnl development files for its embedded nl80211 driver.
WITHOUT_LIBNL_SCAN ?=
NL_CFLAGS :=
NL_LDLIBS :=
ifeq ($(WITHOUT_LIBNL_SCAN),)
NL_CFLAGS := $(HOSTAP_NL_CFLAGS)
NL_LDLIBS := $(HOSTAP_NL_LDLIBS)
ifneq ($(strip $(NL_LDLIBS)),)
BINS += $(BUILD)/uinit-wlan-scan
endif
endif

COMMON_SRC = src/util.c src/fs.c src/conf.c src/nl.c src/dhcp.c src/ipv6.c
COMMON_OBJ = $(COMMON_SRC:src/%.c=$(BUILD)/%.o)

WIRELESS_COMMON_SRC = src/util.c src/fs.c src/wireless-conf.c src/supplicant.c \
	src/hostap-os.c
WIRELESS_COMMON_OBJ = $(WIRELESS_COMMON_SRC:src/%.c=$(BUILD)/%.o) \
	$(BUILD)/wpa_ctrl.o $(BUILD)/hostap-embedded.o

HEADERS = include/uinit-net.h include/uinit-wireless.h

all: $(BINS)

$(BUILD)/%.o: src/%.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/uinit-netd: $(BUILD)/uinit-netd.o $(COMMON_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(BUILD)/uinit-resolved: $(BUILD)/uinit-resolved.o $(COMMON_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(CRYPTO_LDLIBS)

$(BUILD)/uinit-wirelessd: $(BUILD)/uinit-wirelessd.o $(WIRELESS_COMMON_OBJ) \
	$(HOSTAP_ARCHIVE) | check-hostap-deps
	$(CC) $(CFLAGS) $(LDFLAGS) -pthread -o $@ $(filter-out check-hostap-deps,$^) \
		-Wl,-Bdynamic $(HOSTAP_LDLIBS)

$(HOSTAP_ARCHIVE): $(HOSTAP_SOURCE_FILES) \
	$(HOSTAP_MAKE_DIR)/uinit-embedded.mk | $(BUILD) check-hostap-deps
	$(MAKE) -C $(HOSTAP_MAKE_DIR) -f uinit-embedded.mk \
		CC="$(CC)" AR="$(AR)" UINIT_ARCHIVE="$(abspath $@)"

$(BUILD)/uinit-netd.o: src/uinit-netd.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/uinit-resolved.o: src/uinit-resolved.c src/root-anchor.h $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(CRYPTO_CFLAGS) -c -o $@ $<

$(BUILD)/uinit-wirelessd.o: src/uinit-wirelessd.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/supplicant.o: src/supplicant.c $(HEADERS) $(HOSTAP_CTRL_HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -Ivendor/hostap/src/common -pthread -c -o $@ $<

$(BUILD)/wpa_ctrl.o: vendor/hostap/src/common/wpa_ctrl.c $(HOSTAP_CTRL_HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(HOSTAP_CTRL_CFLAGS) -c -o $@ $<

$(BUILD)/hostap-os.o: src/hostap-os.c vendor/hostap/src/utils/os.h | $(BUILD)
	$(CC) $(CFLAGS) -DUINIT_EMBEDDED_HOSTAP -Ivendor/hostap/src/utils -c -o $@ $<

$(BUILD)/hostap-embedded.o: src/hostap-embedded.c $(HEADERS) \
		$(HOSTAP_ROOT)/src/utils/includes.h $(HOSTAP_ROOT)/src/utils/eloop.h \
		$(HOSTAP_MAKE_DIR)/wpa_supplicant_i.h | $(BUILD) check-hostap-deps
	$(CC) $(CFLAGS) -Wno-unused-parameter -pthread -I$(HOSTAP_ROOT)/src \
		-I$(HOSTAP_ROOT)/src/utils -I$(HOSTAP_MAKE_DIR) -c -o $@ $<

$(BUILD)/uinit-wlan-scan.o: src/uinit-wlan-scan.c | $(BUILD) check-hostap-deps
	$(CC) $(CFLAGS) $(NL_CFLAGS) -c -o $@ $<

$(BUILD)/uinit-wlan-scan: $(BUILD)/uinit-wlan-scan.o | check-hostap-deps
	$(CC) $(CFLAGS) $(LDFLAGS) -Wl,-Bdynamic -o $@ $^ $(NL_LDLIBS)

$(BUILD):
	mkdir -p $@

test: all
	sh tests/test_units.sh
	sh tests/test_wireless_units.sh
	sh tests/test_wireless_e2e.sh
	sh tests/test_e2e.sh

install: all
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 0755 $(BUILD)/uinit-netd "$(DESTDIR)$(PREFIX)/bin/uinit-netd"
	install -m 0755 $(BUILD)/uinit-resolved "$(DESTDIR)$(PREFIX)/bin/uinit-resolved"
	install -m 0755 $(BUILD)/uinit-wirelessd "$(DESTDIR)$(PREFIX)/bin/uinit-wirelessd"
	if [ -f $(BUILD)/uinit-wlan-scan ]; then \
		install -m 0755 $(BUILD)/uinit-wlan-scan "$(DESTDIR)$(PREFIX)/bin/uinit-wlan-scan"; \
	fi
	install -d "$(DESTDIR)$(PREFIX)/share/doc/uinit-network/hostap"
	install -m 0644 third_party/BSD-3-Clause.txt "$(DESTDIR)$(PREFIX)/share/doc/uinit-network/"
	install -m 0644 third_party/LGPL-2.1.txt "$(DESTDIR)$(PREFIX)/share/doc/uinit-network/"
	install -m 0644 THIRD-PARTY-LICENSES.md "$(DESTDIR)$(PREFIX)/share/doc/uinit-network/"
	install -m 0644 vendor/hostap/COPYING vendor/hostap/README \
		"$(DESTDIR)$(PREFIX)/share/doc/uinit-network/hostap/"
	install -m 0644 vendor/hostap/embedded/UPSTREAM-MANIFEST.md \
		"$(DESTDIR)$(PREFIX)/share/doc/uinit-network/hostap/"

clean:
	rm -rf $(BUILD) $(HOSTAP_ROOT)/build

.PHONY: all test install clean
