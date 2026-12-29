CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror

BUILD ?= build

all: $(BUILD)/pyappc

$(BUILD):
	mkdir -p $@

$(BUILD)/pyappc: pyappc.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $<

test: all
	@$(BUILD)/pyappc 2>&1 | grep -q 'usage:'
	@sh tests/test_native_build.sh
	@echo 'pyappc usage test passed'

clean:
	rm -rf $(BUILD)

.PHONY: all test clean
