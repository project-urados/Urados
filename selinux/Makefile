# Build, check and load the Urados SELinux policy module.
#
# The module is compiled in MLS mode (checkmodule -M) because the reference
# base policy is MLS and the module must link against it. Requires
# checkpolicy, policycoreutils (semodule_package) and semodule-utils.
#
#   make            build urados.pp (generates the slot section first)
#   make check      verify urados.te is up to date and compiles
#   make refbase    unpack the reference base modules into $(BASE_DIR)
#   make verify     link against BASE_DIR, expand, and run verify_policy.py
#   make install    semodule -i urados.pp (on an SELinux target)
#   make relabel    restorecon the fixed Urados trees
#   make remove     semodule -r urados
#   make clean

MODULE   := urados
TE       := $(MODULE).te
FC       := $(MODULE).fc
BUILD    := build
MOD      := $(BUILD)/$(MODULE).mod
PP       := $(BUILD)/$(MODULE).pp
LINKED   := $(BUILD)/linked.pp
POLICY   := $(BUILD)/policy.33

# Directory of unpacked base modules (base.pp, unconfined.pp, ...) used by
# `make verify`. Each *.pp here is a binary module from the reference base.
BASE_DIR ?= $(BUILD)/refbase
BASE_PP  ?= $(BASE_DIR)/base.pp
BASE_EXTRA ?= $(BASE_DIR)/unconfined.pp
BASE_MODULE_DIR ?=

PYTHON   ?= python3

all: $(PP)

$(TE): tools/gen_slots.py
	$(PYTHON) tools/gen_slots.py

$(BUILD):
	mkdir -p $(BUILD)

$(MOD): $(TE) | $(BUILD)
	checkmodule -M -m -o $@ $(TE)

$(PP): $(MOD) $(FC)
	semodule_package -o $@ -m $(MOD) -f $(FC)

check:
	$(PYTHON) tools/gen_slots.py --check
	$(MAKE) $(MOD)
	@echo "check: $(TE) is up to date and compiles (MLS)"

$(LINKED): $(PP)
	@test -f $(BASE_PP) || { echo "verify: base module $(BASE_PP) not found; set BASE_DIR"; exit 1; }
	semodule_link -o $@ $(BASE_PP) $(BASE_EXTRA) $(PP)

$(POLICY): $(LINKED)
	semodule_expand $(LINKED) $(POLICY)

verify: $(POLICY)
	$(PYTHON) tools/verify_policy.py $(POLICY)

install: $(PP)
	semodule -i $(PP)

remove:
	-semodule -r $(MODULE)

# Only the fixed trees are relabelled recursively. /run/app and /data/app are
# parents: restorecon on the parent alone, never -R. A recursive relabel
# would reset per-app slot labels to unassigned and break running apps.
relabel:
	restorecon -Rv /data/app_progs /etc/urados/keys /etc/urados/system-keys \
		/urados/bin/user /urados/bin/system \
		/urados/local/bin/urpkg /urados/local/bin/urdev 2>/dev/null || true
	restorecon -v /run/app /data/app 2>/dev/null || true

refbase:
	@test -n "$(BASE_MODULE_DIR)" || { echo "refbase: set BASE_MODULE_DIR to the directory containing base.pp.bz2 and unconfined.pp.bz2"; exit 1; }
	mkdir -p $(BASE_DIR)
	for f in base unconfined; do \
		bzip2 -dc "$(BASE_MODULE_DIR)/$$f.pp.bz2" > $(BASE_DIR)/$$f.pp || exit 1; done

clean:
	rm -rf $(BUILD)

.PHONY: all check refbase verify install remove relabel clean
