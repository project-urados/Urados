.DEFAULT_GOAL := uinit-embedded
include Makefile

# Reuse the upstream object/dependency graph, but archive only the station
# engine objects. This target never builds wpa_supplicant, wpa_cli or tools.
UINIT_OBJS := $(filter-out %/main.o,$(OBJS))
UINIT_ARCHIVE ?= $(OBIN)libhostap-embedded.a

.PHONY: uinit-embedded
uinit-embedded: $(UINIT_OBJS)
	$(AR) rcs "$(UINIT_ARCHIVE)" $(UINIT_OBJS)
