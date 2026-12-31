# Top-level build for Urados. Builds components and utilities without needing
# to compile from inside a subdirectory.
#
#   make              build all components and utilities
#   make pkg_mgr      build only urpkg and urdev
#   make pyapp        build only the C PyApp compiler
#   make uinit        build only Uinit
#   make usysctl      build only usysctl
#   make sys-fw-manager
#                     build only sys-fw-manager (firmware search path setter)
#   make network      build uinit-netd, uinit-resolved, uinit-wirelessd
#                     and (unless WITHOUT_LIBNL_SCAN=1) uinit-wlan-scan
#   make grow-data    build the UUID-guarded ext4 partition growth utility
#   make initvendorfs build the early-boot vendor grower (grow-ext4-early)
#   make hw-init     build the early-boot hardware and firmware initializer
#   make uinit STATIC_LIB=blkid
#                     statically link Uinit's blkid library and dependencies
#   make test         build, then run the end-to-end suite (needs passwordless
#                     sudo for package-manager tests; see pkg_mgr/tests/test_e2e.sh)
#   make install      install user-space binaries into $(DESTDIR)$(PREFIX)/bin
#   make clean        remove all component build output
#
# Requirements: see each component Makefile for its dependencies. A target
# only checks the dependencies of the component it builds.

PREFIX  ?= /urados/local
DESTDIR ?=

PKG_MGR = pkg_mgr
INIT    = init
USYSCTL = usysctl
SYSFW   = sys-fw-manager
NETWORK = network
PYAPP   = pyapp
VENDOR  = initvendorfs
HWINIT  = hw-init
TOOLS   = urpkg urdev

all: pkg_mgr uinit usysctl sys-fw-manager network pyapp grow-data initvendorfs hw-init

pkg_mgr:
	$(MAKE) -C $(PKG_MGR) all

pyapp:
	$(MAKE) -C $(PYAPP) all

uinit:
	$(MAKE) -C $(INIT) all

usysctl:
	$(MAKE) -C $(USYSCTL) all

sys-fw-manager:
	$(MAKE) -C $(SYSFW) all

network:
	$(MAKE) -C $(NETWORK) all

grow-data:
	$(MAKE) -C $(VENDOR) all

initvendorfs:
	$(MAKE) -C $(VENDOR) all

hw-init:
	$(MAKE) -C $(HWINIT) all

test: pkg_mgr usysctl sys-fw-manager network pyapp grow-data initvendorfs hw-init
	$(MAKE) -C $(PKG_MGR) test
	$(MAKE) -C $(USYSCTL) test
	$(MAKE) -C $(SYSFW) test
	$(MAKE) -C $(NETWORK) test
	$(MAKE) -C $(PYAPP) test
	$(MAKE) -C $(VENDOR) test

install: pkg_mgr usysctl sys-fw-manager network pyapp grow-data initvendorfs hw-init
	install -d "$(DESTDIR)$(PREFIX)/bin"
	for t in $(TOOLS); do \
		install -m 0755 "$(PKG_MGR)/build/$$t" "$(DESTDIR)$(PREFIX)/bin/$$t" || exit 1; \
	done
	install -m 0755 "$(PYAPP)/build/pyappc" "$(DESTDIR)$(PREFIX)/bin/pyappc"
	install -m 0755 "$(USYSCTL)/build/usysctl" "$(DESTDIR)$(PREFIX)/bin/usysctl"
	install -m 0755 "$(SYSFW)/build/sys-fw-manager" "$(DESTDIR)$(PREFIX)/bin/sys-fw-manager"
	install -m 0755 "$(HWINIT)/hw-init" "$(DESTDIR)$(PREFIX)/bin/hw-init"
	install -m 0755 "$(NETWORK)/build/uinit-netd" "$(DESTDIR)$(PREFIX)/bin/uinit-netd"
	install -m 0755 "$(NETWORK)/build/uinit-resolved" "$(DESTDIR)$(PREFIX)/bin/uinit-resolved"
	install -m 0755 "$(VENDOR)/build/grow-ext4-early" "$(DESTDIR)$(PREFIX)/bin/grow-ext4-early"
	install -m 0755 "$(NETWORK)/build/uinit-wirelessd" "$(DESTDIR)$(PREFIX)/bin/uinit-wirelessd"
	if [ -f "$(NETWORK)/build/uinit-wlan-scan" ]; then \
		install -m 0755 "$(NETWORK)/build/uinit-wlan-scan" "$(DESTDIR)$(PREFIX)/bin/uinit-wlan-scan"; \
	fi
	install -d "$(DESTDIR)$(PREFIX)/share/doc/uinit-network"
	install -d "$(DESTDIR)$(PREFIX)/share/doc/uinit-network/hostap"
	install -m 0644 "$(NETWORK)/third_party/BSD-3-Clause.txt" "$(DESTDIR)$(PREFIX)/share/doc/uinit-network/"
	install -m 0644 "$(NETWORK)/third_party/LGPL-2.1.txt" "$(DESTDIR)$(PREFIX)/share/doc/uinit-network/"
	install -m 0644 "$(NETWORK)/THIRD-PARTY-LICENSES.md" "$(DESTDIR)$(PREFIX)/share/doc/uinit-network/"
	install -m 0644 "$(NETWORK)/vendor/hostap/COPYING" "$(NETWORK)/vendor/hostap/README" \
		"$(DESTDIR)$(PREFIX)/share/doc/uinit-network/hostap/"
	install -m 0644 "$(NETWORK)/vendor/hostap/embedded/UPSTREAM-MANIFEST.md" \
		"$(DESTDIR)$(PREFIX)/share/doc/uinit-network/hostap/"

clean:
	$(MAKE) -C $(PKG_MGR) clean
	$(MAKE) -C $(PYAPP) clean
	$(MAKE) -C $(INIT) clean
	$(MAKE) -C $(USYSCTL) clean
	$(MAKE) -C $(SYSFW) clean
	$(MAKE) -C $(NETWORK) clean
	$(MAKE) -C $(VENDOR) clean
	$(MAKE) -C $(HWINIT) clean

.PHONY: all pkg_mgr pyapp uinit usysctl sys-fw-manager network grow-data initvendorfs hw-init test install clean
