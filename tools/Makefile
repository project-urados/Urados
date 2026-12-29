# grow-ext4-partition: UUID-guarded, grow-only ext4 partition expansion.
# The binary is inert unless --apply is explicitly supplied.

CC      ?= cc
CFLAGS  ?= -O2 -g
PREFIX  ?= /usr/local
DESTDIR ?=

BIN = build/grow-ext4-partition

all: $(BIN)

$(BIN): grow-ext4-partition.c | build
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Werror -o $@ $<

build:
	mkdir -p build

test: $(BIN)
	$(BIN) --help >/dev/null
	@if $(BIN) --reserve-mib 0 >/dev/null 2>&1; then \
		echo "invalid reserve unexpectedly accepted" >&2; exit 1; \
	fi
	@if $(BIN) --device /dev/null >/dev/null 2>&1; then \
		echo "non-block device unexpectedly accepted" >&2; exit 1; \
	fi

install: $(BIN)
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 0755 $(BIN) "$(DESTDIR)$(PREFIX)/bin/grow-ext4-partition"

clean:
	rm -rf build

.PHONY: all test install clean
