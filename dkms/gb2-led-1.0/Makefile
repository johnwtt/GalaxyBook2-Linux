obj-m := leds-ktd202x.o

KVERSION ?= $(shell uname -r)
KDIR     ?= /lib/modules/$(KVERSION)/build
PWD      := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

install:
	$(MAKE) -C $(KDIR) M=$(PWD) modules_install
	depmod -a $(KVERSION)

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

.PHONY: all install clean
