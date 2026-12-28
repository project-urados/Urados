# uinit network stack: uinit-netd (link/IPv4+IPv6 manager), uinit-resolved
# (loopback DNS forwarder), uinit-wirelessd (wireless association via an
# external wpa_supplicant), and uinit-wlan-scan (optional nl80211 scan
# helper). See ../docs/NETWORK.md and ../docs/WIRELESS.md.
#
# License boundary (see THIRD-PARTY-LICENSES.md):
#   - uinit-netd / uinit-resolved: libc + Linux UAPI headers only
#     (uinit-resolved additionally links libcrypto dynamically, as before).
#   - uinit-wirelessd: vendored BSD-3-Clause wpa_ctrl client
#     (vendor/hostap/) + libc. No wpa_supplicant code is linked in; the
#     supplicant is an external child process.
#   - uinit-wlan-scan: the ONLY binary that links libnl (LGPL-2.1), and
#     it is always linked dynamically (-Wl,-Bdynamic). Static linking
#     of libnl is refused below so the LGPL relink requirement for
#     proprietary/BSD distribution can never be violated by accident.
#     Set WITHOUT_LIBNL_SCAN=1 to skip this helper entirely.

CC      ?= cc
CFLAGS  ?= -O2 -g
PREFIX  ?= /usr/local
DESTDIR ?=

CFLAGS += -std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE -Iinclude
BUILD  = build
BINS   = $(BUILD)/uinit-netd $(BUILD)/uinit-resolved $(BUILD)/uinit-wirelessd

# uinit-resolved uses OpenSSL libcrypto for DNSSEC verification.
PKG_CONFIG ?= pkg-config
CRYPTO_CFLAGS := $(shell $(PKG_CONFIG) --cflags libcrypto 2>/dev/null)
CRYPTO_LDLIBS := $(shell $(PKG_CONFIG) --libs libcrypto 2>/dev/null || echo -lcrypto)

# Vendored hostap control client (BSD-3-Clause). Built with the Unix
# control-socket transport only; the UDP and named-pipe transports are
# not compiled in. The shim headers in vendor/hostap/src/{utils,common}
# are Urados-authored (Apache-2.0) and exist solely so the upstream
# wpa_ctrl.c compiles unmodified.
HOSTAP_CFLAGS = -DCONFIG_CTRL_IFACE -DCONFIG_CTRL_IFACE_UNIX \
	-Ivendor/hostap/src/common -Ivendor/hostap/src/utils
HOSTAP_OBJ = $(BUILD)/wpa_ctrl.o $(BUILD)/hostap-os.o

# libnl (LGPL-2.1) for the scan helper only. Always dynamic.
WITHOUT_LIBNL_SCAN ?=
NL_CFLAGS :=
NL_LDLIBS :=
ifeq ($(WITHOUT_LIBNL_SCAN),)
NL_CFLAGS := $(shell $(PKG_CONFIG) --cflags libnl-genl-3.0 2>/dev/null)
NL_LDLIBS := $(shell $(PKG_CONFIG) --libs libnl-genl-3.0 2>/dev/null)
ifneq ($(NL_LDLIBS),)
BINS += $(BUILD)/uinit-wlan-scan
endif
endif

# Refuse static linking of the LGPL library into the scan helper.
STATIC_LIBNL ?=
ifneq ($(STATIC_LIBNL),)
$(error STATIC_LIBNL is not supported: libnl (LGPL-2.1) must remain dynamically linked; use WITHOUT_LIBNL_SCAN=1 to omit uinit-wlan-scan)
endif

COMMON_SRC = src/util.c src/fs.c src/conf.c src/nl.c src/dhcp.c src/ipv6.c
COMMON_OBJ = $(COMMON_SRC:src/%.c=$(BUILD)/%.o)

WIRELESS_COMMON_SRC = src/util.c src/fs.c src/wireless-conf.c src/supplicant.c src/hostap-os.c
WIRELESS_COMMON_OBJ = $(WIRELESS_COMMON_SRC:src/%.c=$(BUILD)/%.o) $(BUILD)/wpa_ctrl.o

HEADERS = include/uinit-net.h include/uinit-wireless.h
HOSTAP_HEADERS = vendor/hostap/src/common/wpa_ctrl.h \
	vendor/hostap/src/common/common.h \
	vendor/hostap/src/utils/includes.h vendor/hostap/src/utils/os.h

all: $(BINS)

$(BUILD)/%.o: src/%.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/uinit-netd: $(BUILD)/uinit-netd.o $(COMMON_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(BUILD)/uinit-resolved: $(BUILD)/uinit-resolved.o $(COMMON_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(CRYPTO_LDLIBS)

$(BUILD)/uinit-wirelessd: $(BUILD)/uinit-wirelessd.o $(WIRELESS_COMMON_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(BUILD)/uinit-wlan-scan: $(BUILD)/uinit-wlan-scan.o
	$(CC) $(CFLAGS) $(LDFLAGS) -Wl,-Bdynamic -o $@ $^ $(NL_LDLIBS)

$(BUILD)/uinit-netd.o: src/uinit-netd.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/uinit-resolved.o: src/uinit-resolved.c src/root-anchor.h $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(CRYPTO_CFLAGS) -c -o $@ $<

$(BUILD)/uinit-wirelessd.o: src/uinit-wirelessd.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/supplicant.o: src/supplicant.c $(HEADERS) $(HOSTAP_HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -Ivendor/hostap/src/common -c -o $@ $<

$(BUILD)/wpa_ctrl.o: vendor/hostap/src/common/wpa_ctrl.c $(HOSTAP_HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(HOSTAP_CFLAGS) -c -o $@ $<

$(BUILD)/hostap-os.o: src/hostap-os.c vendor/hostap/src/utils/os.h | $(BUILD)
	$(CC) $(CFLAGS) -Ivendor/hostap/src/utils -c -o $@ $<

$(BUILD)/uinit-wlan-scan.o: src/uinit-wlan-scan.c | $(BUILD)
	$(CC) $(CFLAGS) $(NL_CFLAGS) -c -o $@ $<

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
	install -d "$(DESTDIR)$(PREFIX)/share/doc/uinit-network"
	install -m 0644 third_party/BSD-3-Clause.txt "$(DESTDIR)$(PREFIX)/share/doc/uinit-network/"
	install -m 0644 third_party/LGPL-2.1.txt "$(DESTDIR)$(PREFIX)/share/doc/uinit-network/"
	install -m 0644 THIRD-PARTY-LICENSES.md "$(DESTDIR)$(PREFIX)/share/doc/uinit-network/"

clean:
	rm -rf $(BUILD)

.PHONY: all test install clean
