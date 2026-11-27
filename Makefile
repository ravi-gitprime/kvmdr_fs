# SPDX-License-Identifier: GPL-3.0-or-later
CC      ?= cc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu11 -Wall -Wextra -Werror -Wshadow -Iinclude -Isrc \
           -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
LDLIBS  += -lpthread

FUSE_CFLAGS := $(shell pkg-config --cflags fuse3 2>/dev/null)
FUSE_LIBS   := $(shell pkg-config --libs fuse3 2>/dev/null)

LIB_SRC := src/crc32c.c src/dev.c src/journal.c src/alloc.c src/inode.c \
           src/dir.c src/fs.c src/mkfs.c src/fsck.c
LIB_OBJ := $(LIB_SRC:.c=.o)
HDRS    := include/kfs_format.h src/kfs.h

PREFIX  ?= /usr/local
SBINDIR ?= $(PREFIX)/sbin

all: mkfs.kvmdr_fs fsck.kvmdr_fs kvmdr_fsd

src/%.o: src/%.c $(HDRS)
	$(CC) $(CFLAGS) -c -o $@ $<

libkvmdrfs.a: $(LIB_OBJ)
	$(AR) rcs $@ $^

mkfs.kvmdr_fs: tools/mkfs_main.c libkvmdrfs.a $(HDRS)
	$(CC) $(CFLAGS) -o $@ $< libkvmdrfs.a $(LDLIBS)

fsck.kvmdr_fs: tools/fsck_main.c libkvmdrfs.a $(HDRS)
	$(CC) $(CFLAGS) -o $@ $< libkvmdrfs.a $(LDLIBS)

kvmdr_fsd: daemon/kvmdr_fsd.c libkvmdrfs.a $(HDRS)
	@if [ -z "$(FUSE_LIBS)" ]; then echo "fuse3 development files not found (install libfuse3-dev or fuse3-devel)"; exit 1; fi
	$(CC) $(CFLAGS) $(FUSE_CFLAGS) -o $@ $< libkvmdrfs.a $(FUSE_LIBS) $(LDLIBS)

# Core tests run against a file backed device, built with sanitizers.
tests/test_core: tests/test_core.c $(LIB_SRC) $(HDRS)
	$(CC) $(CFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer \
	      -o $@ tests/test_core.c $(LIB_SRC) $(LDLIBS)

test: tests/test_core
	./tests/test_core

fuse-test: all
	./tests/fuse_smoke.sh

install: all
	install -d $(DESTDIR)$(SBINDIR)
	install -m 0755 mkfs.kvmdr_fs fsck.kvmdr_fs kvmdr_fsd $(DESTDIR)$(SBINDIR)/

clean:
	rm -f $(LIB_OBJ) libkvmdrfs.a mkfs.kvmdr_fs fsck.kvmdr_fs kvmdr_fsd tests/test_core

.PHONY: all test fuse-test install clean
