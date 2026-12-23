PREFIX     ?= /usr/local
BINDIR     ?= $(PREFIX)/bin
CC         ?= cc
CFLAGS     ?= -O2
# WERROR=1 makes warnings fatal; `make check` sets it, a plain `make` does not,
# so a newer compiler's new warning never breaks a downstream build.
WERROR     ?=
WARNINGS    = -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Wpedantic -Wshadow -Wconversion \
              $(if $(WERROR),-Werror)
PKG_CONFIG ?= pkg-config
X_CFLAGS   := $(shell $(PKG_CONFIG) --cflags x11 xext 2>/dev/null)
X_LIBS     := $(shell $(PKG_CONFIG) --libs x11 xext 2>/dev/null || echo -lX11 -lXext)

.PHONY: all check lint install clean

all: dt-bg

dt-bg: dt-bg.c
	$(CC) $(CFLAGS) $(WARNINGS) $(X_CFLAGS) -o $@ dt-bg.c $(LDFLAGS) $(X_LIBS)

tests/xprobe: tests/xprobe.c
	$(CC) $(CFLAGS) $(WARNINGS) $(X_CFLAGS) -o $@ tests/xprobe.c $(LDFLAGS) $(X_LIBS)

check: WERROR = 1
check: dt-bg tests/xprobe
	sh tests/smoke.sh

lint:
	shellcheck -s sh run.sh tests/smoke.sh

install: dt-bg
	install -d $(DESTDIR)$(BINDIR)
	install -m 0755 dt-bg $(DESTDIR)$(BINDIR)/dt-bg
	install -m 0755 run.sh $(DESTDIR)$(BINDIR)/dtbg

clean:
	rm -f dt-bg tests/xprobe
