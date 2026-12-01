/* SPDX-License-Identifier: GPL-2.0 */
/*
 * AXON - internal driver definitions.
 *
 * Teaching note: keep a small private header for device state and register
 * definitions shared across driver compilation units. UAPI (user-visible ABI)
 * will live separately under include/uapi/ in later phases.
 */
#ifndef AXON_H
#define AXON_H

#include <linux/pci.h>
#include <linux/cdev.h>
#include <linux/mutex.h>

#define AXON_DRV_NAME "axon"

/* PCI identity - must match spec/axon-hw-interface.md and QEMU device. */
#define AXON_VENDOR_ID 0x1AAD
#define AXON_DEVICE_ID 0xA001

/* BAR0 register offsets */
#define AXON_REG_ID          0x000
#define AXON_REG_VERSION     0x004
#define AXON_REG_CAP         0x008
#define AXON_REG_STATUS      0x00C
#define AXON_REG_IRQ_STATUS  0x010
#define AXON_REG_IRQ_MASK    0x014
#define AXON_REG_CMD_OPCODE  0x018
#define AXON_REG_CMD_CTRL    0x01C
#define AXON_REG_SRC_A_LO    0x020
#define AXON_REG_SRC_A_HI    0x024
#define AXON_REG_SRC_B_LO    0x028
#define AXON_REG_SRC_B_HI    0x02C
#define AXON_REG_DST_LO      0x030
#define AXON_REG_DST_HI      0x034
#define AXON_REG_LEN         0x038
#define AXON_REG_DIMS        0x03C
#define AXON_REG_COMPLETION  0x040
#define AXON_REG_ERR_DETAIL  0x044

#define AXON_MAGIC   0x41584F4E /* "AXON" little-endian in register */

/* STATUS bits */
#define AXON_STATUS_BUSY BIT(0)
#define AXON_STATUS_DONE BIT(1)
#define AXON_STATUS_ERR  BIT(2)

/* CMD_CTRL bits */
#define AXON_CMD_START       BIT(0)
#define AXON_CMD_ABORT       BIT(1)
#define AXON_CMD_IRQ_ON_DONE BIT(2)

/* IRQ bits */
#define AXON_IRQ_DONE  BIT(0)
#define AXON_IRQ_ERR   BIT(1)

/* Opcodes */
#define AXON_OP_COPY   0
#define AXON_OP_VADD   1
#define AXON_OP_DOT    2
#define AXON_OP_MATMUL 3

struct axon_dev {
	struct pci_dev *pdev;
	void __iomem *bar0;
	resource_size_t bar0_len;
};

static inline u32 axon_read32(struct axon_dev *adev, u32 off)
{
	return ioread32(adev->bar0 + off);
}

static inline void axon_write32(struct axon_dev *adev, u32 off, u32 val)
{
	iowrite32(val, adev->bar0 + off);
}

#endif /* AXON_H */
