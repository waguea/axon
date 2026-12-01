/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _AXON_UAPI_H_
#define _AXON_UAPI_H_

#include <linux/types.h>
#include <linux/ioctl.h>

#define AXON_IOC_MAGIC 'A'

/*
 * struct axon_vadd_cmd - userspace VADD request
 *
 * Phase 2 ABI: kernel copies src arrays from userspace, submits command to
 * device via MMIO+DMA, copies result back. Later phases will add pinned-buffer
 * / zero-copy paths.
 */
struct axon_vadd_cmd {
	__u64 src_a; /* userspace pointer to int32_t[len] */
	__u64 src_b; /* userspace pointer to int32_t[len] */
	__u64 dst;   /* userspace pointer to int32_t[len] */
	__u32 len;   /* element count */
	__u32 flags; /* reserved, must be 0 */
};

#define AXON_IOCTL_VADD _IOWR(AXON_IOC_MAGIC, 0x01, struct axon_vadd_cmd)

#define AXON_CAP_COPY   (1u << 0)
#define AXON_CAP_VADD   (1u << 1)
#define AXON_CAP_DOT    (1u << 2)
#define AXON_CAP_MATMUL (1u << 3)
#define AXON_CAP_MSI    (1u << 8)
#define AXON_CAP_DMA64  (1u << 16)

#define AXON_OP_COPY   0u
#define AXON_OP_VADD   1u
#define AXON_OP_DOT    2u
#define AXON_OP_MATMUL 3u

struct axon_exec_cmd {
	__u64 src_a;
	__u64 src_b;
	__u64 dst;
	__u32 len;
	__u32 dims;
	__u32 opcode;
	__u32 flags;
};

struct axon_info {
	__u32 version;
	__u32 caps;
	__u32 max_len;
	__u32 ring_size;
};

#define AXON_IOCTL_EXEC     _IOWR(AXON_IOC_MAGIC, 0x02, struct axon_exec_cmd)
#define AXON_IOCTL_GET_INFO _IOR(AXON_IOC_MAGIC, 0x03, struct axon_info)

#endif /* _AXON_UAPI_H_ */
