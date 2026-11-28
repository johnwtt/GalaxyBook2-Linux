CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra -Wno-unused-parameter
LDFLAGS ?=

PREFIX  ?= /usr
BINDIR  ?= $(PREFIX)/bin

all: w737-tablet-mode

w737-tablet-mode: w737-tablet-mode.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

install: w737-tablet-mode
	install -D -m 0755 w737-tablet-mode $(DESTDIR)$(BINDIR)/w737-tablet-mode

clean:
	rm -f w737-tablet-mode

.PHONY: all install clean
