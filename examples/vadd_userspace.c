#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define AXON_IOC_MAGIC 'A'
struct axon_vadd_cmd {
	uint64_t src_a;
	uint64_t src_b;
	uint64_t dst;
	uint32_t len;
	uint32_t flags;
};
#define AXON_IOCTL_VADD _IOWR(AXON_IOC_MAGIC, 0x01, struct axon_vadd_cmd)

int main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "/dev/axon0";
	uint32_t len = 1024;
	int32_t *a, *b, *out;
	struct axon_vadd_cmd cmd;
	int fd, ret;
	uint32_t i;

	fd = open(dev, O_RDWR);
	if (fd < 0) { perror("open"); return 1; }
	a = calloc(len, sizeof(*a));
	b = calloc(len, sizeof(*b));
	out = calloc(len, sizeof(*out));
	if (!a || !b || !out) { perror("calloc"); return 1; }
	for (i = 0; i < len; i++) { a[i] = i; b[i] = 100000 + i; out[i] = -1; }

	memset(&cmd, 0, sizeof(cmd));
	cmd.src_a = (uint64_t)(uintptr_t)a;
	cmd.src_b = (uint64_t)(uintptr_t)b;
	cmd.dst = (uint64_t)(uintptr_t)out;
	cmd.len = len;
	ret = ioctl(fd, AXON_IOCTL_VADD, &cmd);
	if (ret < 0) { perror("ioctl AXON_IOCTL_VADD"); return 1; }
	for (i = 0; i < len; i++) {
		int32_t expect = a[i] + b[i];
		if (out[i] != expect) {
			fprintf(stderr, "mismatch i=%u got=%d expect=%d\n", i, out[i], expect);
			return 2;
		}
	}
	printf("VADD userspace OK len=%u dev=%s\n", len, dev);
	close(fd);
	free(a); free(b); free(out);
	return 0;
}
