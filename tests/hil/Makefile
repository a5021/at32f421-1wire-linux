PYTHON ?= python3
MINUTES ?= 20

.PHONY: all driver fuse lifecycle direct fault soak clean

all: driver fuse lifecycle direct fault

driver:
	$(PYTHON) hil.py driver --json /tmp/hil-driver.json

fuse:
	$(PYTHON) hil.py fuse --json /tmp/hil-fuse.json

lifecycle:
	$(PYTHON) hil.py lifecycle --json /tmp/hil-lifecycle.json

direct:
	$(PYTHON) hil.py direct --json /tmp/hil-direct.json

fault:
	$(PYTHON) hil.py fault --json /tmp/hil-fault.json

soak:
	$(PYTHON) hil.py soak --minutes $(MINUTES) --json /tmp/hil-soak.json

clean:
	rm -rf captures/*.sr __pycache__
