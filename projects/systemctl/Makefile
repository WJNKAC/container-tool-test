CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra
PKGCFG  ?= pkg-config
DBUS_CFLAGS := $(shell $(PKGCFG) --cflags dbus-1)
DBUS_LIBS   := $(shell $(PKGCFG) --libs dbus-1)

all: systemctl

systemctl: systemctl.c
	$(CC) $(CFLAGS) $(DBUS_CFLAGS) -o $@ $< $(DBUS_LIBS)

clean:
	rm -f systemctl

install: systemctl
	install -m 755 systemctl $(DESTDIR)/usr/local/bin/systemctl

.PHONY: all clean install
