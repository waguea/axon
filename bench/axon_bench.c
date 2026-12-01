#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define AXON_IOC_MAGIC 'A'
#define AXON_IOCTL_EXEC _IOWR(AXON_IOC_MAGIC, 0x02, struct axon_exec_cmd)
#define AXON_OP_VADD 1u

struct axon_exec_cmd {
	uint64_t src_a;
	uint64_t src_b;
	uint64_t dst;
	uint32_t len;
	uint32_t dims;
	uint32_t opcode;
	uint32_t flags;
};

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

int main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "/dev/axon0";
	uint32_t len = argc > 2 ? (uint32_t)strtoul(argv[2], NULL, 10) : 1024;
	uint32_t iterations = argc > 3 ? (uint32_t)strtoul(argv[3], NULL, 10) : 100;
	int32_t *a, *b, *out;
	struct axon_exec_cmd cmd;
	uint64_t start, elapsed;
	int fd, ret;
	uint32_t i, n;

	if (!len || len > 4096 || !iterations) {
		fprintf(stderr, "usage: axon_bench [device] [len<=4096] [iterations]\n");
		return 1;
	}
	a = calloc(len, sizeof(*a));
	b = calloc(len, sizeof(*b));
	out = calloc(len, sizeof(*out));
	if (!a || !b || !out) {
		perror("calloc");
		return 1;
	}
	for (i = 0; i < len; i++) {
		a[i] = (int32_t)i;
		b[i] = (int32_t)(1000 + i);
	}
	fd = open(dev, O_RDWR);
	if (fd < 0) {
		perror("open");
		return 1;
	}

	start = now_ns();
	for (n = 0; n < iterations; n++) {
		memset(&cmd, 0, sizeof(cmd));
		cmd.src_a = (uint64_t)(uintptr_t)a;
		cmd.src_b = (uint64_t)(uintptr_t)b;
		cmd.dst = (uint64_t)(uintptr_t)out;
		cmd.len = len;
		cmd.opcode = AXON_OP_VADD;
		ret = ioctl(fd, AXON_IOCTL_EXEC, &cmd);
		if (ret < 0) {
			perror("ioctl AXON_IOCTL_EXEC");
			close(fd);
			return 1;
		}
	}
	elapsed = now_ns() - start;

	for (i = 0; i < len; i++) {
		if (out[i] != a[i] + b[i]) {
			fprintf(stderr, "result mismatch i=%u\n", i);
			close(fd);
			return 2;
		}
	}
	printf("len=%u iterations=%u elapsed_ms=%.3f mean_us=%.3f throughput_melem_s=%.3f\n",
	       len, iterations, elapsed / 1000000.0,
	       elapsed / (1000.0 * iterations),
	       (double)len * iterations * 1000000.0 / elapsed);
	close(fd);
	free(a);
	free(b);
	free(out);
	return 0;
}
