CC ?= cc
CFLAGS ?= -O2 -pipe
CPPFLAGS ?= -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L
LDFLAGS ?=
LDLIBS ?=
STATIC ?= 1

TARGET := hw-init
SOURCES := src/hw-init.c
OBJECTS := $(SOURCES:.c=.o)

# Use STATIC=1 for an initvendorfs-compatible standalone binary.
ifeq ($(STATIC),1)
LDFLAGS += -static
endif

CFLAGS += -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wformat=2

.PHONY: all clean install

all: $(TARGET)

$(TARGET): $(OBJECTS)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

src/%.o: src/%.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c -o $@ $<

-include $(OBJECTS:.o=.d)

install: $(TARGET)
	install -D -m 0755 $(TARGET) $(DESTDIR)/vendor/bin/$(TARGET)

clean:
	rm -f $(TARGET) $(OBJECTS) $(OBJECTS:.o=.d)
