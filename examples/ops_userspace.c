#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "axon_uapi.h"

static int exec_op(int fd, uint32_t opcode, uint32_t len, uint32_t dims,
		   const int32_t *a, const int32_t *b, int32_t *out)
{
	struct axon_exec_cmd cmd;

	memset(&cmd, 0, sizeof(cmd));
	cmd.src_a = (uint64_t)(uintptr_t)a;
	cmd.src_b = (uint64_t)(uintptr_t)b;
	cmd.dst = (uint64_t)(uintptr_t)out;
	cmd.len = len;
	cmd.dims = dims;
	cmd.opcode = opcode;
	return ioctl(fd, AXON_IOCTL_EXEC, &cmd);
}

int main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "/dev/axon0";
	struct axon_info info;
	int32_t a[32], b[32], out[32];
	int32_t ma[20], mb[15], mout[12];
	int64_t expect;
	uint32_t i, row, col, idx, dims;
	int fd, ret;

	fd = open(dev, O_RDWR);
	if (fd < 0) { perror("open"); return 1; }

	memset(&info, 0, sizeof(info));
	ret = ioctl(fd, AXON_IOCTL_GET_INFO, &info);
	if (ret < 0) { perror("ioctl AXON_IOCTL_GET_INFO"); return 1; }
	printf("version=0x%08x caps=0x%08x max_len=%u ring_size=%u\n",
	       info.version, info.caps, info.max_len, info.ring_size);
	if (!(info.caps & AXON_CAP_COPY) || !(info.caps & AXON_CAP_VADD) ||
	    !(info.caps & AXON_CAP_DOT) || !(info.caps & AXON_CAP_MATMUL) ||
	    !(info.caps & AXON_CAP_ASYNC)) {
		fprintf(stderr, "missing opcode capability\n");
		return 2;
	}

	for (i = 0; i < 32; i++) { a[i] = (int32_t)i - 7; b[i] = 1000 + (int32_t)i; out[i] = -1; }
	ret = exec_op(fd, AXON_OP_COPY, 32, 0, a, NULL, out);
	if (ret < 0) { perror("ioctl COPY"); return 1; }
	for (i = 0; i < 32; i++)
		if (out[i] != a[i]) { fprintf(stderr, "COPY mismatch i=%u\n", i); return 2; }

	for (i = 0; i < 32; i++) out[i] = -1;
	ret = exec_op(fd, AXON_OP_VADD, 32, 0, a, b, out);
	if (ret < 0) { perror("ioctl VADD"); return 1; }
	for (i = 0; i < 32; i++)
		if (out[i] != a[i] + b[i]) { fprintf(stderr, "VADD mismatch i=%u\n", i); return 2; }

	expect = 0;
	for (i = 0; i < 32; i++) expect += (int64_t)a[i] * b[i];
	out[0] = -1;
	ret = exec_op(fd, AXON_OP_DOT, 32, 0, a, b, out);
	if (ret < 0) { perror("ioctl DOT"); return 1; }
	if (out[0] != (int32_t)expect) { fprintf(stderr, "DOT mismatch got=%d\n", out[0]); return 2; }

	for (i = 0; i < 20; i++) ma[i] = (int32_t)i + 1;
	for (i = 0; i < 15; i++) mb[i] = (int32_t)(i % 3) + 2;
	for (i = 0; i < 12; i++) mout[i] = -1;
	dims = 4u | (5u << 10) | (3u << 20);
	ret = exec_op(fd, AXON_OP_MATMUL, 0, dims, ma, mb, mout);
	if (ret < 0) { perror("ioctl MATMUL"); return 1; }
	for (row = 0; row < 4; row++) {
		for (col = 0; col < 3; col++) {
			expect = 0;
			for (idx = 0; idx < 5; idx++)
				expect += (int64_t)ma[row * 5 + idx] * mb[idx * 3 + col];
			if (mout[row * 3 + col] != (int32_t)expect) {
				fprintf(stderr, "MATMUL mismatch row=%u col=%u\n", row, col);
				return 2;
			}
		}
	}

	ret = exec_op(fd, 99, 1, 0, a, b, out);
	if (ret == 0 || errno != EINVAL) {
		fprintf(stderr, "invalid opcode was not rejected\n");
		return 2;
	}

	printf("AXON ops userspace OK dev=%s\n", dev);
	close(fd);
	return 0;
}
