# Build all three Linux/POSIX C programs.
CC      ?= gcc
CFLAGS  ?= -std=c11 -O2 -g -Wall -Wextra -Wpedantic -Wshadow -Wformat=2
CPPFLAGS += -D_FILE_OFFSET_BITS=64
PTHREAD  = -pthread

PROGRAMS = sender receiver garbler

.PHONY: all clean test

all: $(PROGRAMS)

sender: sender.c blast_protocol.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(PTHREAD) -o $@ sender.c

receiver: receiver.c blast_protocol.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(PTHREAD) -o $@ receiver.c

garbler: garbler.c blast_protocol.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ garbler.c

test: all
	./tests/test_local.sh

clean:
	rm -f $(PROGRAMS)
