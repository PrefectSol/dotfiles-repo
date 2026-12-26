PREFIX = /usr/local
CFLAGS ?= -O2
CFLAGS += -std=c99 -Wall -Wextra -pedantic -D_DEFAULT_SOURCE
X11CFLAGS = $(shell pkg-config --cflags x11)
X11LIBS = $(shell pkg-config --libs x11)
XFIXESCFLAGS = $(shell pkg-config --cflags x11 xfixes)
XFIXESLIBS = $(shell pkg-config --libs x11 xfixes)
BIN = distro-clipserve distro-clipwatch distro-lang sb-sys distro-click

all: $(BIN)

distro-clipserve: clipserve.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(X11CFLAGS) $(LDFLAGS) -o $@ clipserve.c $(X11LIBS)

distro-clipwatch: clipwatch.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(XFIXESCFLAGS) $(LDFLAGS) -o $@ clipwatch.c $(XFIXESLIBS)

distro-lang: lang.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(X11CFLAGS) $(LDFLAGS) -o $@ lang.c $(X11LIBS)

sb-sys: sbsys.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ sbsys.c

distro-click: click.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ click.c

install: all
	install -Dm755 -t $(DESTDIR)$(PREFIX)/bin $(BIN)
	install -Dm644 70-distro-click.rules $(DESTDIR)$(PREFIX)/lib/udev/rules.d/70-distro-click.rules
	install -Dm644 distro-click.service $(DESTDIR)$(PREFIX)/lib/systemd/user/distro-click.service

clean:
	rm -f $(BIN)

.PHONY: all install clean
