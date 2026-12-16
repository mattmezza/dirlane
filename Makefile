CC ?= cc
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share
PKG_CONFIG ?= pkg-config
VERSION ?= 0.3.3
BUILD ?= build

PACKAGES = x11 xext cairo-xlib pangocairo fontconfig gio-unix-2.0 libarchive libwebp
CPPFLAGS += -D_GNU_SOURCE -DDIRLANE_DATA_DIR='"$(DATADIR)/dirlane"' -Isrc -Iassets \
            -Ivendor/cui -isystem vendor/stb $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
CFLAGS ?= -O2
WARNINGS = -std=c11 -Wall -Wextra -Wpedantic
SOURCES = app config cui ipc main model ops portal render thumbnail ui x11
OBJECTS = $(addprefix $(BUILD)/,$(addsuffix .o,$(SOURCES)))

ifeq ($(STATIC),1)
CPPFLAGS += -DDIRLANE_STATIC
RELEASE_LDFLAGS = -static -flto=auto -Wno-inline -Wl,--wrap=g_getenv,-Map,$(BUILD)/dirlane.map
LDLIBS += -Wl,--start-group $(shell $(PKG_CONFIG) --static --libs $(PACKAGES)) \
          -lm -lstdc++ -leconf -Wl,--end-group
OBJECTS += $(BUILD)/static.o
else
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PACKAGES)) -lm
endif

.PHONY: all clean check install release
.DEFAULT_GOAL := all
ifneq ($(filter clean,$(MAKECMDGOALS)),)
.NOTPARALLEL:
endif

all: $(BUILD)/dirlane

$(BUILD)/dirlane: $(OBJECTS)
	$(CC) $(LDFLAGS) $(RELEASE_LDFLAGS) -o $@ $(OBJECTS) $(LDLIBS)

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: src/%.c Makefile | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -MMD -MP -c $< -o $@

$(BUILD)/main.o: CPPFLAGS += -DDIRLANE_VERSION='"$(VERSION)"'

-include $(OBJECTS:.o=.d)

install: $(BUILD)/dirlane
	install -Dm755 $(BUILD)/dirlane "$(DESTDIR)$(BINDIR)/dirlane"
	DIRLANE_DATADIR="$(DESTDIR)$(DATADIR)" DIRLANE_EXEC="$(BINDIR)/dirlane" sh tools/install-data.sh .

check: all
	dbus-run-session -- xvfb-run -a -s '-screen 0 1280x800x24 -dpi 96 -noreset' python3 tests/x11.py "$(BUILD)/dirlane"

release: export name := $(name)
release:
	sh tools/release.sh

clean:
	rm -rf "$(BUILD)"
