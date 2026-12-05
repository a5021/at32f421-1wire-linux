# SPDX-License-Identifier: MIT
CC      ?= cc
CFLAGS  ?= -O2 -g -Wall -Wextra
CPPFLAGS += -I../protocol
FUSE_CFLAGS := $(shell pkg-config --cflags fuse3 2>/dev/null)
FUSE_LIBS   := $(shell pkg-config --libs fuse3 2>/dev/null || echo -lfuse3)
LDLIBS  += $(FUSE_LIBS) -lpthread

TARGET := 1wirefs
SRC    := src/1wirefs.c

all: $(TARGET)

$(TARGET): $(SRC) ../protocol/at32f421_regs.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(FUSE_CFLAGS) $(SRC) -o $@ $(LDFLAGS) $(LDLIBS)

install: $(TARGET)
	install -D -m 0755 $(TARGET) /usr/local/sbin/$(TARGET)

clean:
	rm -f $(TARGET)

.PHONY: all install clean
