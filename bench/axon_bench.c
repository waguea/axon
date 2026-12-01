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
#define AXON_IOCTL_SUBMIT _IOWR(AXON_IOC_MAGIC, 0x04, struct axon_submit_cmd)
#define AXON_IOCTL_WAIT _IOWR(AXON_IOC_MAGIC, 0x05, struct axon_wait_cmd)
#define AXON_IOCTL_KICK _IO(AXON_IOC_MAGIC, 0x06)
#define AXON_OP_VADD 1u
#define AXON_SUBMIT_DEFER (1u << 0)

struct axon_submit_cmd {
	uint64_t src_a;
	uint64_t src_b;
	uint64_t dst;
	uint32_t len;
	uint32_t dims;
	uint32_t opcode;
	uint32_t flags;
	uint64_t tag;
};

struct axon_wait_cmd {
	uint64_t tag;
	uint32_t flags;
	uint32_t timeout_ms;
	int32_t status;
	uint32_t err_detail;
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
	uint32_t depth = argc > 4 ? (uint32_t)strtoul(argv[4], NULL, 10) : 1;
	int32_t *a, *b, *out;
	struct axon_submit_cmd cmd;
	struct axon_wait_cmd wr;
	uint64_t *tags;
	uint64_t start, elapsed;
	int fd, ret;
	uint32_t i, batch, done = 0;

	if (!len || len > 4096 || !iterations || !depth || depth > 63) {
		fprintf(stderr,
			"usage: axon_bench [device] [len<=4096] [iterations] [depth<=63]\n");
		return 1;
	}
	tags = calloc(depth, sizeof(*tags));
	if (!tags) {
		perror("calloc tags");
		return 1;
	}
	a = calloc(len, sizeof(*a));
	b = calloc(len, sizeof(*b));
	out = calloc(len, sizeof(*out));
	if (!a || !b || !out) {
		perror("calloc");
		free(tags);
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
	while (done < iterations) {
		batch = iterations - done;
		if (batch > depth)
			batch = depth;
		for (i = 0; i < batch; i++) {
			memset(&cmd, 0, sizeof(cmd));
			cmd.src_a = (uint64_t)(uintptr_t)a;
			cmd.src_b = (uint64_t)(uintptr_t)b;
			cmd.dst = (uint64_t)(uintptr_t)out;
			cmd.len = len;
			cmd.opcode = AXON_OP_VADD;
			cmd.flags = batch > 1 ? AXON_SUBMIT_DEFER : 0;
			ret = ioctl(fd, AXON_IOCTL_SUBMIT, &cmd);
			if (ret < 0) {
				perror("ioctl AXON_IOCTL_SUBMIT");
				close(fd);
				return 1;
			}
			tags[i] = cmd.tag;
		}
		if (batch > 1 && ioctl(fd, AXON_IOCTL_KICK) < 0) {
			perror("ioctl AXON_IOCTL_KICK");
			close(fd);
			return 1;
		}
		for (i = 0; i < batch; i++) {
			memset(&wr, 0, sizeof(wr));
			wr.tag = tags[i];
			wr.timeout_ms = 1000;
			if (ioctl(fd, AXON_IOCTL_WAIT, &wr) < 0) {
				perror("ioctl AXON_IOCTL_WAIT");
				close(fd);
				return 1;
			}
			if (wr.status) {
				fprintf(stderr, "wait failed tag=%" PRIu64 " status=%d\n",
					tags[i], wr.status);
				close(fd);
				return 2;
			}
		}
		done += batch;
	}
	elapsed = now_ns() - start;

	for (i = 0; i < len; i++) {
		if (out[i] != a[i] + b[i]) {
			fprintf(stderr, "result mismatch i=%u\n", i);
			close(fd);
			return 2;
		}
	}
	printf("len=%u iterations=%u depth=%u elapsed_ms=%.3f mean_us=%.3f throughput_melem_s=%.3f\n",
	       len, iterations, depth, elapsed / 1000000.0,
	       elapsed / (1000.0 * iterations),
	       (double)len * iterations * 1000000.0 / elapsed);
	close(fd);
	free(a);
	free(b);
	free(out);
	free(tags);
	return 0;
}
