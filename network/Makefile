# uinit network stack placeholders: uinit-netd and uinit-resolved.
# These executables provide no network services yet; see ../docs/NETWORK.md.

CC      ?= cc
CFLAGS  ?= -O2 -g
PREFIX  ?= /usr/local
DESTDIR ?=

CFLAGS += -std=c11 -Wall -Wextra -Werror
BUILD  = build
BINS   = $(BUILD)/uinit-netd $(BUILD)/uinit-resolved

all: $(BINS)

$(BUILD)/uinit-netd: src/uinit-netd.c | $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

$(BUILD)/uinit-resolved: src/uinit-resolved.c | $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

$(BUILD):
	mkdir -p $@

test: all
	sh tests/test_skeleton.sh

install: all
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 0755 $(BUILD)/uinit-netd "$(DESTDIR)$(PREFIX)/bin/uinit-netd"
	install -m 0755 $(BUILD)/uinit-resolved "$(DESTDIR)$(PREFIX)/bin/uinit-resolved"

clean:
	rm -rf $(BUILD)

.PHONY: all test install clean
