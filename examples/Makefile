CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Werror
CPPFLAGS ?= -I../kernel

all: ops_userspace vadd_userspace async_userspace

ops_userspace: ops_userspace.c ../kernel/axon_uapi.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<

vadd_userspace: vadd_userspace.c ../kernel/axon_uapi.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<

async_userspace: async_userspace.c ../kernel/axon_uapi.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<

clean:
	rm -f ops_userspace vadd_userspace async_userspace

.PHONY: all clean
