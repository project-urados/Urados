# uinit network stack: uinit-netd (link/IPv4 manager) and uinit-resolved
# uinit network stack: uinit-netd (link/IPv4+IPv6 manager) and uinit-resolved
# (loopback DNS forwarder). See ../docs/NETWORK.md.

CC      ?= cc
CFLAGS  ?= -O2 -g
PREFIX  ?= /usr/local
DESTDIR ?=

CFLAGS += -std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE -Iinclude
BUILD  = build
BINS   = $(BUILD)/uinit-netd $(BUILD)/uinit-resolved

# uinit-resolved uses OpenSSL libcrypto for DNSSEC verification.
PKG_CONFIG ?= pkg-config
CRYPTO_CFLAGS := $(shell $(PKG_CONFIG) --cflags libcrypto 2>/dev/null)
CRYPTO_LDLIBS := $(shell $(PKG_CONFIG) --libs libcrypto 2>/dev/null || echo -lcrypto)

COMMON_SRC = src/util.c src/fs.c src/conf.c src/nl.c src/dhcp.c src/ipv6.c
COMMON_OBJ = $(COMMON_SRC:src/%.c=$(BUILD)/%.o)

HEADERS = include/uinit-net.h

all: $(BINS)

$(BUILD)/%.o: src/%.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/uinit-netd: $(BUILD)/uinit-netd.o $(COMMON_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(BUILD)/uinit-resolved: $(BUILD)/uinit-resolved.o $(COMMON_OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(CRYPTO_LDLIBS)

$(BUILD)/uinit-netd.o: src/uinit-netd.c $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/uinit-resolved.o: src/uinit-resolved.c src/root-anchor.h $(HEADERS) | $(BUILD)
	$(CC) $(CFLAGS) $(CRYPTO_CFLAGS) -c -o $@ $<

$(BUILD):
	mkdir -p $@

test: all
	sh tests/test_units.sh
	sh tests/test_e2e.sh

install: all
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 0755 $(BUILD)/uinit-netd "$(DESTDIR)$(PREFIX)/bin/uinit-netd"
	install -m 0755 $(BUILD)/uinit-resolved "$(DESTDIR)$(PREFIX)/bin/uinit-resolved"

clean:
	rm -rf $(BUILD)

.PHONY: all test install clean
