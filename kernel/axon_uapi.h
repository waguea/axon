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

#endif /* _AXON_UAPI_H_ */
