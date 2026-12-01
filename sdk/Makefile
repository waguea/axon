CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Werror

all: libaxon.a

libaxon.a: axon.o
	$(AR) rcs $@ $<

axon.o: axon.c axon.h
	$(CC) $(CFLAGS) -I. -c -o $@ axon.c

test: all
	$(CC) $(CFLAGS) -I. -o axon_sdk_test axon_sdk_test.c libaxon.a

clean:
	rm -f axon.o libaxon.a axon_sdk_test
