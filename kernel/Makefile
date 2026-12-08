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
HOSTCC ?= cc
HOSTCFLAGS ?= -std=c99 -Wall -Wextra -Werror -I. -I../protocol

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

host-test: tests/test_decode tests/test_ioctl
	./tests/test_decode
	./tests/test_ioctl

tests/test_decode: tests/test_decode.c ../protocol/at32f421_decode.h ../protocol/at32f421_regs.h ../protocol/at32f421_vectors.h
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tests/test_decode.c

tests/test_ioctl: tests/test_ioctl.c at32f421_ioctl_check.h ../protocol/at32f421_regs.h
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tests/test_ioctl.c

install: all
	$(MAKE) -C $(KDIR) M=$(PWD) modules_install
	depmod -a

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f tests/test_decode tests/test_ioctl

.PHONY: all install clean host-test
