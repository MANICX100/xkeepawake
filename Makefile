CC      ?= cc
PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin
TARGET   = xkeepawake

SRCS     = src/main.c src/x11.c src/dbus.c src/inhibit.c src/icon.c
HDRS     = src/x11.h src/dbus.h src/inhibit.h src/icon.h

# Prioritise: 1. Performance (-O3 -flto), 2. RAM usage, 3. Binary size
CFLAGS  ?= -O3 -flto -ffunction-sections -fdata-sections -fvisibility=hidden
WARN     = -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wconversion -Wno-sign-conversion
XCB_CFLAGS := $(shell pkg-config --cflags xcb 2>/dev/null)
XCB_LIBS   := $(shell pkg-config --libs xcb 2>/dev/null || echo "-lxcb")

LDFLAGS ?= -flto -Wl,--gc-sections -Wl,-O1 -Wl,--as-needed

.PHONY: all clean install uninstall test test-tray size

all: $(TARGET)

$(TARGET): $(SRCS) $(HDRS)
	$(CC) $(WARN) $(CFLAGS) $(XCB_CFLAGS) $(SRCS) -o $@ $(LDFLAGS) $(XCB_LIBS)
	@command -v strip >/dev/null 2>&1 && strip --strip-all $@ || true

test: tests/test_unit
	./tests/test_unit

test-tray: $(TARGET)
	xvfb-run -a -s "-screen 0 800x600x24" sh tests/test_tray.sh

tests/test_unit: tests/test_unit.c $(SRCS) $(HDRS)
	$(CC) $(WARN) -O2 -DXKEEPAWAKE_UNIT_TEST tests/test_unit.c src/dbus.c src/icon.c src/main.c src/inhibit.c src/x11.c $(XCB_CFLAGS) -o $@ $(XCB_LIBS)

size: $(TARGET)
	@ls -lh $(TARGET)
	@size $(TARGET)
	@ldd $(TARGET)

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/$(TARGET)

clean:
	rm -f $(TARGET) tests/test_unit *.o
