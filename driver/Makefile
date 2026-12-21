# SPDX-License-Identifier: GPL-2.0
VERSION := $(shell tr -d '\n' < VERSION)

obj-m += victus_battery_limiter.o
ccflags-y += -DDRIVER_VERSION='"$(VERSION)"'

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(CURDIR)

all: modules

modules:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

modules_install:
	$(MAKE) -C $(KDIR) M=$(PWD) modules_install
	depmod -a

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

test: all
	modinfo victus_battery_limiter.ko

load:
	insmod victus_battery_limiter.ko

unload:
	rmmod victus_battery_limiter

.PHONY: all modules modules_install clean test load unload
