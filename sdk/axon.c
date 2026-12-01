#include "axon.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define AXON_IOC_MAGIC 'A'
#define AXON_IOCTL_GET_INFO _IOR(AXON_IOC_MAGIC, 0x03, struct axon_info_ioctl)
#define AXON_IOCTL_EXEC _IOWR(AXON_IOC_MAGIC, 0x02, struct axon_exec_ioctl)
#define AXON_IOCTL_SUBMIT _IOWR(AXON_IOC_MAGIC, 0x04, struct axon_submit_ioctl)
#define AXON_IOCTL_WAIT _IOWR(AXON_IOC_MAGIC, 0x05, struct axon_wait_ioctl)
#define AXON_IOCTL_KICK _IO(AXON_IOC_MAGIC, 0x06)

struct axon_info_ioctl {
	uint32_t version;
	uint32_t caps;
	uint32_t max_len;
	uint32_t ring_size;
};

struct axon_exec_ioctl {
	uint64_t src_a;
	uint64_t src_b;
	uint64_t dst;
	uint32_t len;
	uint32_t dims;
	uint32_t opcode;
	uint32_t flags;
};

struct axon_submit_ioctl {
	uint64_t src_a;
	uint64_t src_b;
	uint64_t dst;
	uint32_t len;
	uint32_t dims;
	uint32_t opcode;
	uint32_t flags;
	uint64_t tag;
};

struct axon_wait_ioctl {
	uint64_t tag;
	uint32_t flags;
	uint32_t timeout_ms;
	int32_t status;
	uint32_t err_detail;
};

struct axon_device {
	int fd;
};

struct axon_device *axon_open(const char *path)
{
	struct axon_device *dev = calloc(1, sizeof(*dev));
	if (!dev)
		return NULL;
	dev->fd = open(path ? path : "/dev/axon0", O_RDWR);
	if (dev->fd < 0) {
		free(dev);
		return NULL;
	}
	return dev;
}

void axon_close(struct axon_device *dev)
{
	if (!dev)
		return;
	close(dev->fd);
	free(dev);
}

int axon_get_info(struct axon_device *dev, struct axon_info *info)
{
	struct axon_info_ioctl kinfo;
	if (!dev || !info)
		return -EINVAL;
	if (ioctl(dev->fd, AXON_IOCTL_GET_INFO, &kinfo) < 0)
		return -errno;
	info->version = kinfo.version;
	info->caps = kinfo.caps;
	info->max_len = kinfo.max_len;
	info->ring_size = kinfo.ring_size;
	return 0;
}

static int axon_exec(struct axon_device *dev, uint32_t opcode, uint32_t len,
		     uint32_t dims, const int32_t *a, const int32_t *b,
		     int32_t *dst)
{
	struct axon_exec_ioctl cmd;
	if (!dev || !a || !dst)
		return -EINVAL;
	memset(&cmd, 0, sizeof(cmd));
	cmd.src_a = (uint64_t)(uintptr_t)a;
	cmd.src_b = (uint64_t)(uintptr_t)b;
	cmd.dst = (uint64_t)(uintptr_t)dst;
	cmd.len = len;
	cmd.dims = dims;
	cmd.opcode = opcode;
	if (ioctl(dev->fd, AXON_IOCTL_EXEC, &cmd) < 0)
		return -errno;
	return 0;
}

int axon_copy(struct axon_device *dev, const int32_t *src, int32_t *dst, uint32_t len)
{
	return axon_exec(dev, AXON_OP_COPY, len, 0, src, NULL, dst);
}

int axon_vadd(struct axon_device *dev, const int32_t *a, const int32_t *b,
	      int32_t *dst, uint32_t len)
{
	if (!b)
		return -EINVAL;
	return axon_exec(dev, AXON_OP_VADD, len, 0, a, b, dst);
}

int axon_dot(struct axon_device *dev, const int32_t *a, const int32_t *b,
	     uint32_t len, int32_t *result)
{
	if (!b)
		return -EINVAL;
	return axon_exec(dev, AXON_OP_DOT, len, 0, a, b, result);
}

int axon_matmul(struct axon_device *dev, const int32_t *a, const int32_t *b,
		int32_t *c, uint32_t m, uint32_t k, uint32_t n)
{
	uint32_t dims;
	if (!m || !k || !n || m > 1023 || k > 1023 || n > 1023)
		return -EINVAL;
	dims = m | (k << 10) | (n << 20);
	return axon_exec(dev, AXON_OP_MATMUL, 0, dims, a, b, c);
}

int axon_submit(struct axon_device *dev, uint32_t opcode, const int32_t *a,
		const int32_t *b, int32_t *dst, uint32_t len, uint32_t dims,
		uint32_t flags, uint64_t *tag)
{
	struct axon_submit_ioctl cmd;

	if (!dev || !a || !dst || !tag)
		return -EINVAL;
	if (flags & ~AXON_SUBMIT_DEFER)
		return -EINVAL;
	memset(&cmd, 0, sizeof(cmd));
	cmd.src_a = (uint64_t)(uintptr_t)a;
	cmd.src_b = (uint64_t)(uintptr_t)b;
	cmd.dst = (uint64_t)(uintptr_t)dst;
	cmd.len = len;
	cmd.dims = dims;
	cmd.opcode = opcode;
	cmd.flags = flags;
	if (ioctl(dev->fd, AXON_IOCTL_SUBMIT, &cmd) < 0)
		return -errno;
	*tag = cmd.tag;
	return 0;
}

int axon_wait(struct axon_device *dev, uint64_t tag, uint32_t timeout_ms,
	      uint32_t flags, struct axon_wait_result *result)
{
	struct axon_wait_ioctl cmd;

	if (!dev)
		return -EINVAL;
	if (flags & ~AXON_WAIT_NONBLOCK)
		return -EINVAL;
	memset(&cmd, 0, sizeof(cmd));
	cmd.tag = tag;
	cmd.flags = flags;
	cmd.timeout_ms = timeout_ms;
	if (ioctl(dev->fd, AXON_IOCTL_WAIT, &cmd) < 0)
		return -errno;
	if (result) {
		result->status = cmd.status;
		result->err_detail = cmd.err_detail;
	}
	return 0;
}

int axon_kick(struct axon_device *dev)
{
	if (!dev)
		return -EINVAL;
	if (ioctl(dev->fd, AXON_IOCTL_KICK) < 0)
		return -errno;
	return 0;
}

const char *axon_error_string(int err)
{
	if (err < 0)
		err = -err;
	return strerror(err);
}
