PREFIX = /usr/local
PKGS = x11 xft xinerama xtst fontconfig libpulse
CFLAGS ?= -O2
CFLAGS += -pthread -std=c11 -Wall -Wextra -pedantic -D_GNU_SOURCE $(shell pkg-config --cflags $(PKGS))
LDLIBS += $(shell pkg-config --libs $(PKGS)) -lm

all: distro-panel

distro-panel: panel.c config.h colors.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ panel.c $(LDLIBS)

install: distro-panel
	install -Dm755 distro-panel $(DESTDIR)$(PREFIX)/bin/distro-panel

clean:
	rm -f distro-panel

.PHONY: all install clean
