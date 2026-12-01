CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Werror

all: axon_bench

axon_bench: axon_bench.c ../kernel/axon_uapi.h
	$(CC) $(CFLAGS) -o $@ axon_bench.c

clean:
	rm -f axon_bench
