# Build/load the Urados SELinux skeleton module.
#
# This is a standalone checkmodule module (no refpolicy build system):
# it only needs checkpolicy + policycoreutils on the build host.
#
#   make          build urados.pp
#   make install  semodule -i urados.pp
#   make relabel  restorecon the Urados trees (run after install)
#   make check    list the module / show its types (needs setools)
#   make clean

MODULE  := urados
TE      := $(MODULE).te
FC      := $(MODULE).fc
MOD     := $(MODULE).mod
PP      := $(MODULE).pp

all: $(PP)

$(MOD): $(TE)
	checkmodule -m -o $@ $<

$(PP): $(MOD) $(FC)
	semodule_package -o $@ -m $(MOD) -f $(FC)

install: $(PP)
	semodule -i $(PP)

remove:
	-semodule -r $(MODULE)

relabel:
	restorecon -Rv /data/app_progs /data/app /run/app \
		/etc/urados/keys /etc/urados/system-keys \
		/urados/bin/user /urados/bin/system \
		/urados/local/bin/urpkg /urados/local/bin/urdev 2>/dev/null || true
	# Re-apply entrypoint labels if urpkg set them (restorecon above
	# resets /run/app/<app>/<entry> to urados_code_t). See README.

check:
	-semodule -l | grep -i $(MODULE)
	-sesearch --allow -s urados_app_t 2>/dev/null | head -n 50

clean:
	rm -f $(MOD) $(PP)

.PHONY: all install remove relabel check clean
