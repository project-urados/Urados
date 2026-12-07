# sys-fw-manager: point the kernel firmware loader at /data/system/lib/firmware
# (or other configured trees).
#
#   make              build build/sys-fw-manager
#   make test         build, then run the unprivileged test suite
#   make install      install into $(DESTDIR)$(PREFIX)/bin
#   make clean        remove build output
#
# Requirements: gcc and GNU make. No external libraries are needed.

CC      ?= cc
CFLAGS  ?= -O2 -g
PREFIX  ?= /usr/local
DESTDIR ?=

BIN     = build/sys-fw-manager
SRC     = $(wildcard src/*.c)
OBJ     = $(patsubst src/%.c,build/%.o,$(SRC))

CFLAGS += -std=c11 -Wall -Wextra -Werror -Iinclude

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ)

build/%.o: src/%.c include/sys_fw_manager.h | build
	$(CC) $(CFLAGS) -c -o $@ $<

build:
	mkdir -p build

test: $(BIN)
	sh tests/test_sys_fw_manager.sh

install: $(BIN)
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 0755 $(BIN) "$(DESTDIR)$(PREFIX)/bin/sys-fw-manager"

clean:
	rm -rf build .test-tmp

.PHONY: all test install clean
