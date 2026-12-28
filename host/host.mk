.POSIX:

SHELL=/bin/sh

CC=cc
CFLAGS=-g -O2 -pipe
CPPFLAGS=
LDFLAGS=
LIBS=
BIOS_HEADER=limine-bios-hdd.h

.PHONY: all
all: limine

.PHONY: clean
clean:
	rm -f limine limine.exe

limine: limine.c $(BIOS_HEADER)
	$(CC) $(CFLAGS) -std=c99 -D_FILE_OFFSET_BITS=64 $(CPPFLAGS) $(LDFLAGS) limine.c $(LIBS) -o $@
