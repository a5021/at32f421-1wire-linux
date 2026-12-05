# SPDX-License-Identifier: MIT
#
# Build the out-of-tree w1 master against the running kernel.
#
#   make                 # build at32f421_w1.ko
#   make install         # install under /lib/modules/$(uname -r)/extra
#   make clean
#
KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

install: all
	$(MAKE) -C $(KDIR) M=$(PWD) modules_install
	depmod -a

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

.PHONY: all install clean
