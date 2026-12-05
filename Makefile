# SPDX-License-Identifier: MIT
.PHONY: all kernel fuse test protocol clean install

all: kernel fuse

kernel:
	$(MAKE) -C kernel

fuse:
	$(MAKE) -C fuse

protocol:
	python3 scripts/check-protocol.py

test: protocol fuse

install: all
	$(MAKE) -C kernel install
	$(MAKE) -C fuse install

clean:
	$(MAKE) -C kernel clean
	$(MAKE) -C fuse clean
