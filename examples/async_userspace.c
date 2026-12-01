#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "axon_uapi.h"

static int submit(int fd, uint32_t opcode, const int32_t *a, const int32_t *b,
		  int32_t *dst, uint32_t len, uint32_t flags, uint64_t *tag)
{
	struct axon_submit_cmd cmd;

	memset(&cmd, 0, sizeof(cmd));
	cmd.src_a = (uint64_t)(uintptr_t)a;
	cmd.src_b = (uint64_t)(uintptr_t)b;
	cmd.dst = (uint64_t)(uintptr_t)dst;
	cmd.len = len;
	cmd.opcode = opcode;
	cmd.flags = flags;
	if (ioctl(fd, AXON_IOCTL_SUBMIT, &cmd) < 0)
		return -1;
	*tag = cmd.tag;
	return 0;
}

static int wait_cmd(int fd, uint64_t tag, uint32_t flags,
		    struct axon_wait_cmd *out)
{
	memset(out, 0, sizeof(*out));
	out->tag = tag;
	out->flags = flags;
	out->timeout_ms = 1000;
	return ioctl(fd, AXON_IOCTL_WAIT, out);
}

int main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "/dev/axon0";
	struct axon_info info;
	struct axon_wait_cmd wr;
	int32_t a[32], b[32], out1[32], out2[32];
	uint64_t tag1, tag2;
	uint32_t i;
	int fd;

	fd = open(dev, O_RDWR);
	if (fd < 0) { perror("open"); return 1; }

	memset(&info, 0, sizeof(info));
	if (ioctl(fd, AXON_IOCTL_GET_INFO, &info) < 0) {
		perror("ioctl AXON_IOCTL_GET_INFO");
		return 1;
	}
	if (!(info.caps & AXON_CAP_ASYNC)) {
		fprintf(stderr, "device does not advertise async submission\n");
		return 2;
	}

	for (i = 0; i < 32; i++) {
		a[i] = (int32_t)i - 7;
		b[i] = 1000 + (int32_t)i;
		out1[i] = -1;
		out2[i] = -1;
	}

	if (submit(fd, AXON_OP_VADD, a, b, out1, 32, AXON_SUBMIT_DEFER, &tag1)) {
		perror("submit VADD");
		return 1;
	}
	if (wait_cmd(fd, tag1, AXON_WAIT_NONBLOCK, &wr) == 0 || errno != EAGAIN) {
		fprintf(stderr, "deferred command unexpectedly completed before KICK\n");
		return 2;
	}
	if (submit(fd, AXON_OP_COPY, a, NULL, out2, 32, AXON_SUBMIT_DEFER, &tag2)) {
		perror("submit COPY");
		return 1;
	}
	if (ioctl(fd, AXON_IOCTL_KICK) < 0) {
		perror("ioctl KICK");
		return 1;
	}

	if (wait_cmd(fd, tag1, 0, &wr) < 0 || wr.status) {
		fprintf(stderr, "wait VADD failed status=%d\n", wr.status);
		return 2;
	}
	for (i = 0; i < 32; i++) {
		if (out1[i] != a[i] + b[i]) {
			fprintf(stderr, "ASYNC VADD mismatch i=%u\n", i);
			return 2;
		}
	}

	if (wait_cmd(fd, tag2, 0, &wr) < 0 || wr.status) {
		fprintf(stderr, "wait COPY failed status=%d\n", wr.status);
		return 2;
	}
	for (i = 0; i < 32; i++) {
		if (out2[i] != a[i]) {
			fprintf(stderr, "ASYNC COPY mismatch i=%u\n", i);
			return 2;
		}
	}

	printf("AXON async userspace OK tags=%llu,%llu\n",
	       (unsigned long long)tag1, (unsigned long long)tag2);
	close(fd);
	return 0;
}
