CC      ?= gcc
.DEFAULT_GOAL := all
CFLAGS  ?= -O2 -march=native -std=c11 -D_GNU_SOURCE \
           -flto -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fno-unwind-tables \
           -fno-pie -fno-plt -fno-ident -s
LDFLAGS ?= -no-pie -Wl,--gc-sections -Wl,--as-needed -Wl,-O1 -s
# Unoptimized, symbol-rich build for the debug target (keeps backtraces,
# is PIE, and never gets stripped).
DEBUG_CFLAGS = -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -std=c11 -D_GNU_SOURCE

PREFIX  ?= /usr/local
BINDIR  := $(PREFIX)/bin

# First-run wallpaper bootstrap. jtlab scans $HOME/Wallpapers for the picker
# and restores the active wallpaper from $HOME/.cache/wallpaper-browser/current.txt
# (two lines: 0|1, then the absolute image path) whenever it starts.
WALLPAPER_SRC  ?= yellow.jpg
WALLPAPER_DIR  ?= $(HOME)/Wallpapers
WALLPAPER_DEST := $(WALLPAPER_DIR)/$(notdir $(WALLPAPER_SRC))
WP_STATE_DIR   := $(HOME)/.cache/wallpaper-browser
WP_STATE_FILE  := $(WP_STATE_DIR)/current.txt

PKGS    = wayland-client pangocairo glib-2.0 gio-2.0 cairo libpipewire-0.3 gdk-pixbuf-2.0 libsoup-3.0 xkbcommon

CFLAGS  += $(shell pkg-config --cflags $(PKGS) 2>/dev/null | sed 's/-I/-isystem /g')
DEBUG_CFLAGS += $(shell pkg-config --cflags $(PKGS) 2>/dev/null | sed 's/-I/-isystem /g')
PKG_LIBS = $(shell pkg-config --libs $(PKGS) 2>/dev/null)

# Aggressive warning set for the hand-written sources.  It is used by the
# normal build too (without -Werror), so new warnings are visible immediately;
# `make strict` turns them into errors.  Generated protocol headers are
# included with -isystem so their own casts do not trip -Wcast-qual.
#
# This is deliberately everything GCC can warn about that is actionable in C11
# without turning normal code into warning soup.  Flags that only produce noise
# for idiomatic C (e.g. -Wpadded) or that conflict with the Wayland/GObject
# headers are intentionally omitted.
WARNFLAGS = -Wall -Wextra -Wpedantic \
            -Wshadow -Wconversion -Wsign-conversion \
            -Wcast-align=strict -Wcast-qual -Wpointer-arith \
            -Wbad-function-cast -Wstrict-prototypes -Wold-style-definition \
            -Wmissing-prototypes -Wmissing-declarations \
            -Wformat=2 -Wformat-security -Wformat-overflow=2 \
            -Wformat-truncation=2 \
            -Wnull-dereference -Wdouble-promotion -Wfloat-equal \
            -Wundef -Wwrite-strings -Wredundant-decls -Wnested-externs \
            -Wswitch-default -Wimplicit-fallthrough=5 \
            -Wlogical-op -Wduplicated-cond -Wduplicated-branches \
            -Wvla -Wdisabled-optimization -Wstrict-overflow=5 \
            -Walloc-zero -Walloc-size-larger-than=9223372036854775807 \
            -Wtrampolines -Wvector-operation-performance \
            -Wbidi-chars=any \
            -Wno-unused-parameter -Wno-missing-field-initializers

STRICT_FLAGS ?= -Werror
STRICT_CFLAGS = -O2 -march=native -std=c11 -D_GNU_SOURCE \
                -fno-strict-aliasing -fno-strict-overflow -I. \
                -isystem $(BUILD_DIR) $(WARNFLAGS) \
                $(shell pkg-config --cflags $(PKGS) 2>/dev/null | sed 's/-I/-isystem /g')

# Static analysis (opt-in).  Reports only; nothing here modifies sources.
TIDY_CHECKS = -*,clang-analyzer-*,bugprone-*,performance-*,readability-*,misc-*,portability-*
tidy:
	clang-tidy -quiet -checks='$(TIDY_CHECKS)' jtlab.c -- $(STRICT_CFLAGS)

cppcheck:
	cppcheck --enable=warning,style,performance,portability --inconclusive \
	         --std=c11 --language=c -I. -I$(BUILD_DIR) \
	         --suppress=missingIncludeSystem jtlab.c

PROTOCOL_DIR = protocols
BUILD_DIR    = build

# Each entry is <name>:<xml path>; generated files are
# <name>-client-protocol.h and <name>-protocol.c. wlroots protocols are
# vendored in protocols/; xdg-shell and ext-workspace come from the
# installed wayland-protocols.
WPD := $(shell pkg-config --variable=pkgdatadir wayland-protocols)
PROTO_LIST = wlr-layer-shell-unstable-v1:$(PROTOCOL_DIR)/wlr-layer-shell-unstable-v1.xml \
             xdg-shell:$(WPD)/stable/xdg-shell/xdg-shell.xml \
             wlr-foreign-toplevel-management-unstable-v1:$(PROTOCOL_DIR)/wlr-foreign-toplevel-management-unstable-v1.xml \
             ext-workspace-v1:$(WPD)/staging/ext-workspace/ext-workspace-v1.xml \
             ext-foreign-toplevel-list-v1:$(WPD)/staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml \
             ext-image-capture-source-v1:$(WPD)/staging/ext-image-capture-source/ext-image-capture-source-v1.xml \
             ext-image-copy-capture-v1:$(WPD)/staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml \
             wlr-gamma-control-unstable-v1:$(PROTOCOL_DIR)/wlr-gamma-control-unstable-v1.xml \
             wlr-screencopy-unstable-v1:$(PROTOCOL_DIR)/wlr-screencopy-unstable-v1.xml \
             virtual-keyboard-unstable-v1:$(PROTOCOL_DIR)/virtual-keyboard-unstable-v1.xml
PROTO_NAMES := $(foreach d,$(PROTO_LIST),$(firstword $(subst :, ,$(d))))

all: jtlab jtlabctl

debug: jtlab-debug

# Seed the wallpaper directory and the persisted state so the first launch has
# a wallpaper. Explicit target (not part of all/install): building must not
# write to $HOME. If setup already exists (the image is installed or a state
# file is present), do nothing at all: no directories, no copy, no state write.
wallpaper: $(WALLPAPER_SRC)
	@if [ -e '$(WALLPAPER_DEST)' ] || [ -s '$(WP_STATE_FILE)' ]; then \
	    echo 'wallpaper already set up; skipping'; \
	else \
	    mkdir -p '$(WALLPAPER_DIR)' '$(WP_STATE_DIR)'; \
	    cp '$<' '$(WALLPAPER_DEST)'; \
	    printf '1\n%s\n' '$(WALLPAPER_DEST)' > '$(WP_STATE_FILE)'; \
	fi

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

# Protocol generation (one template for every protocol in PROTO_LIST).
define proto_rules
$(BUILD_DIR)/$(1)-client-protocol.h: $(2) | $(BUILD_DIR)
	wayland-scanner client-header $$< $$@
$(BUILD_DIR)/$(1)-protocol.c: $(2) | $(BUILD_DIR)
	wayland-scanner private-code $$< $$@
endef
$(foreach d,$(PROTO_LIST),$(eval $(call proto_rules,$(word 1,$(subst :, ,$(d))),$(word 2,$(subst :, ,$(d))))))

PROTO_HDRS = $(foreach n,$(PROTO_NAMES),$(BUILD_DIR)/$(n)-client-protocol.h)
PROTO_SRCS = $(foreach n,$(PROTO_NAMES),$(BUILD_DIR)/$(n)-protocol.c)

# Defined after PROTO_HDRS so the prerequisite list is not expanded while the
# variable is still empty.
strict: $(PROTO_HDRS)
	$(CC) $(STRICT_CFLAGS) $(STRICT_FLAGS) -fsyntax-only jtlab.c jtlabctl.c

PROTO_OBJS = $(PROTO_SRCS:.c=.o)

jtlab.o: jtlab.c config.h $(PROTO_HDRS)
	$(CC) $(CFLAGS) $(WARNFLAGS) -isystem $(BUILD_DIR) -c $< -o $@

$(BUILD_DIR)/%.o: $(BUILD_DIR)/%.c
	$(CC) $(CFLAGS) -I$(BUILD_DIR) -c $< -o $@

jtlab: jtlab.o $(PROTO_OBJS)
	$(CC) $^ -o $@ $(LDFLAGS) $(PKG_LIBS)

# Debug build (ASan/UBSan, -O1). Built WITHOUT the small-binary flags so
# backtraces, symbol names and PIE addresses stay useful, and never stripped.
$(BUILD_DIR)/jtlab-debug.o: jtlab.c config.h $(PROTO_HDRS)
	$(CC) $(DEBUG_CFLAGS) $(WARNFLAGS) -isystem $(BUILD_DIR) -c $< -o $@

$(BUILD_DIR)/%-debug.o: $(BUILD_DIR)/%.c
	$(CC) $(DEBUG_CFLAGS) -I$(BUILD_DIR) -c $< -o $@

DEBUG_OBJS = $(PROTO_SRCS:$(BUILD_DIR)/%.c=$(BUILD_DIR)/%-debug.o)

jtlab-debug: $(BUILD_DIR)/jtlab-debug.o $(DEBUG_OBJS)
	$(CC) $^ -o $@ $(filter-out -s -no-pie,$(LDFLAGS)) $(PKG_LIBS) -fsanitize=address,undefined

jtlabctl: jtlabctl.c
	$(CC) $(CFLAGS) $(WARNFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -rf $(BUILD_DIR) jtlab.o jtlab jtlabctl jtlab-debug

install: jtlab jtlabctl
	install -Dm755 jtlab $(DESTDIR)$(BINDIR)/jtlab
	install -Dm755 jtlabctl $(DESTDIR)$(BINDIR)/jtlabctl

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/jtlab $(DESTDIR)$(BINDIR)/jtlabctl

.PHONY: all clean install uninstall debug strict tidy cppcheck wallpaper
