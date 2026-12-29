CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror -fPIC
CPPFLAGS += -Iinclude
LDFLAGS ?=
LIB = lib/liburados_compositor.so

all: $(LIB)

$(LIB): src/ur_compositor.c include/ur_compositor.h | lib
	$(CC) $(CPPFLAGS) $(CFLAGS) -shared -o $@ src/ur_compositor.c $(LDFLAGS) -lm

lib:
	mkdir -p $@

test: all
	PYTHONPATH=py python3 -m unittest discover -s tests -v

clean:
	rm -f $(LIB)

.PHONY: all test clean
