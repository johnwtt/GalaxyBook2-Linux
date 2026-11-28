CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter
PREFIX ?= /usr/local
TARGET = qsee-supplicant-egis
SRCS = supplicant.c gpfs.c fs.c path.c handle_db.c rpmb_router.c

all: $(TARGET)

$(TARGET): $(SRCS)
	$(CC) $(CFLAGS) -I. -o $@ $^ -lpthread

install: $(TARGET)
	install -d $(DESTDIR)$(PREFIX)/sbin
	install -m 0755 $(TARGET) $(DESTDIR)$(PREFIX)/sbin/qsee-supplicant-egis

clean:
	rm -f $(TARGET)

.PHONY: all install clean
