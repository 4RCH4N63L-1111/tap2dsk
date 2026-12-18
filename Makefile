CFLAGS ?= -O2
CFLAGS += -std=gnu11 -Wall -Wextra
PREFIX ?= $(HOME)/.local

tap2dsk: tap2dsk.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

install: tap2dsk
	install -Dm755 tap2dsk $(DESTDIR)$(PREFIX)/bin/tap2dsk

clean:
	$(RM) tap2dsk

.PHONY: install clean
