# initvendorfs: early-boot components that live on the read-only vendor
# partition (the "initramfs that is not in RAM"). PID 1 mounts the vendor
# partition first, then runs these before mounting the data partition.
#
#   make        build build/grow-ext4-early
#   make test   build, then run the loop-device growth tests (needs sudo,
#               losetup, sfdisk, mkfs.ext4, resize2fs; see tests/)
#   make install
#               install into $(DESTDIR)$(PREFIX)/bin (the vendor tree)
#   make clean  remove build output
#
# The grower is deliberately self-contained: no libblkid, no parted, no
# partprobe at runtime. It parses GPT/MBR and the ext4 superblock directly
# and execs resize2fs by absolute path, because the vendor partition ships
# almost nothing. Build it static (STATIC=1) for the smallest vendor image.

CC      ?= cc
CFLAGS  ?= -O2 -g
PREFIX  ?= /usr/local
DESTDIR ?=
STATIC  ?=

BIN = build/grow-ext4-early
SRC = src/grow-ext4-early.c

ifeq ($(strip $(STATIC)),1)
LDFLAGS += -static
endif

all: $(BIN)

$(BIN): $(SRC) | build
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Werror $(LDFLAGS) -o $@ $<

build:
	mkdir -p build

test: $(BIN)
	sh tests/test_grow_early.sh

install: $(BIN)
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 0755 $(BIN) "$(DESTDIR)$(PREFIX)/bin/grow-ext4-early"

clean:
	rm -rf build

.PHONY: all test install clean
