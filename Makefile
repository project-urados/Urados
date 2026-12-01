# Top-level build for Urados. Builds the package manager, init system, and
# service manager so
# that nothing has to be compiled from inside a subdirectory.
#
#   make              build the package manager, Uinit, and usysctl
#   make pkg_mgr      build only urpkg and urdev
#   make uinit        build only Uinit
#   make usysctl      build only usysctl
#   make uinit STATIC_LIB=blkid
#                     statically link Uinit's blkid library and dependencies
#   make test         build, then run the end-to-end suite (needs passwordless
#                     sudo for package-manager tests; see pkg_mgr/tests/test_e2e.sh)
#   make install      install urpkg, urdev, and usysctl into $(DESTDIR)$(PREFIX)/bin
#   make clean        remove all package-manager, Uinit, and usysctl build output
#
# Requirements: see pkg_mgr/Makefile, init/Makefile, and usysctl/Makefile for
# component dependencies. A target only checks the dependencies of the
# component it builds.

PREFIX  ?= /urados/local
DESTDIR ?=

PKG_MGR = pkg_mgr
INIT    = init
USYSCTL = usysctl
TOOLS   = urpkg urdev

all: pkg_mgr uinit usysctl

pkg_mgr:
	$(MAKE) -C $(PKG_MGR) all

uinit:
	$(MAKE) -C $(INIT) all

usysctl:
	$(MAKE) -C $(USYSCTL) all

test: pkg_mgr usysctl
	$(MAKE) -C $(PKG_MGR) test
	$(MAKE) -C $(USYSCTL) test

install: pkg_mgr usysctl
	install -d "$(DESTDIR)$(PREFIX)/bin"
	for t in $(TOOLS); do \
		install -m 0755 "$(PKG_MGR)/build/$$t" "$(DESTDIR)$(PREFIX)/bin/$$t" || exit 1; \
	done
	install -m 0755 "$(USYSCTL)/build/usysctl" "$(DESTDIR)$(PREFIX)/bin/usysctl"

clean:
	$(MAKE) -C $(PKG_MGR) clean
	$(MAKE) -C $(INIT) clean
	$(MAKE) -C $(USYSCTL) clean

.PHONY: all pkg_mgr uinit usysctl test install clean
