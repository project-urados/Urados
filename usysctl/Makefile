# usysctl: control many system services through one daemon.
#
#   make              build build/usysctl
#   make test         build, then run the end-to-end suite (no root needed)
#   make install      install usysctl into $(DESTDIR)$(PREFIX)/bin
#   make clean        remove build output
#
# Requirements: gcc, pkg-config, and the development files for libxml-2.0.

CC      ?= cc
CFLAGS  ?= -O2 -g
PKG_CONFIG ?= pkg-config
PREFIX  ?= /usr/local
DESTDIR ?=

BIN     = build/usysctl
SRC     = $(wildcard src/*.c)
OBJ     = $(patsubst src/%.c,build/%.o,$(SRC))

CFLAGS += -std=c11 -Wall -Wextra -Werror -Iinclude \
          $(shell $(PKG_CONFIG) --cflags libxml-2.0 2>/dev/null)
LDLIBS += $(shell $(PKG_CONFIG) --libs libxml-2.0 2>/dev/null)

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(LDLIBS)

build/%.o: src/%.c include/usysctl.h | build
	$(CC) $(CFLAGS) -c -o $@ $<

build:
	mkdir -p build

test: $(BIN)
	sh tests/test_usysctl.sh

install: $(BIN)
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 0755 $(BIN) "$(DESTDIR)$(PREFIX)/bin/usysctl"

clean:
	rm -rf build

.PHONY: all test install clean
