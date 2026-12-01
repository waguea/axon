/* SPDX-License-Identifier: GPL-2.0 */
#ifndef AXON_H
#define AXON_H

#include <linux/pci.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/io.h>
#include <linux/list.h>
#include <linux/spinlock.h>

#include "axon_uapi.h"

#define AXON_DRV_NAME "axon"
#define AXON_VENDOR_ID 0x1AAD
#define AXON_DEVICE_ID 0xA001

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

#define AXON_REG_SQ_BASE_LO  0x080
#define AXON_REG_SQ_BASE_HI  0x084
#define AXON_REG_SQ_SIZE     0x088
#define AXON_REG_SQ_TAIL     0x08C
#define AXON_REG_CQ_BASE_LO  0x090
#define AXON_REG_CQ_BASE_HI  0x094
#define AXON_REG_CQ_SIZE     0x098
#define AXON_REG_CQ_HEAD     0x09C
#define AXON_REG_QUEUE_CTRL  0x0A0
#define AXON_REG_CQ_TAIL     0x0A4

#define AXON_MAGIC   0x41584F4E

#define AXON_STATUS_BUSY BIT(0)
#define AXON_STATUS_DONE BIT(1)
#define AXON_STATUS_ERR  BIT(2)

#define AXON_CMD_START       BIT(0)
#define AXON_CMD_ABORT       BIT(1)
#define AXON_CMD_IRQ_ON_DONE BIT(2)

#define AXON_IRQ_DONE  BIT(0)
#define AXON_IRQ_ERR   BIT(1)

#define AXON_MAX_LEN 4096
#define AXON_RING_SIZE 64

struct axon_sqe {
	__u32 opcode;
	__u32 flags;
	__u32 len;
	__u32 dims;
	__u32 tag;
	__u32 reserved;
	__u64 src_a;
	__u64 src_b;
	__u64 dst;
};

struct axon_cqe {
	__u32 tag;
	__u32 status;
	__u32 completion;
	__u32 err_detail;
} __packed;

struct axon_dev {
	struct pci_dev *pdev;
	void __iomem *bar0;
	resource_size_t bar0_len;
	int irq;
	struct mutex cmd_lock; /* serializes SQ publication and doorbells */
	wait_queue_head_t async_wq;
	spinlock_t cq_lock; /* protects CQ head and the in-flight command list */
	struct list_head cmds;
	u32 nr_cmds;
	u32 next_tag;
	u32 irq_count;
	u32 last_irq_status;
	u32 sq_pending;
	struct cdev cdev;
	struct device *chrdev;
	dev_t devt;

	struct axon_sqe *sq;
	struct axon_cqe *cq;
	dma_addr_t sq_dma;
	dma_addr_t cq_dma;
	u32 sq_tail;
	u32 cq_head;
	bool ring_enabled;
};

static inline u32 axon_read32(struct axon_dev *adev, u32 off)
{
	return ioread32(adev->bar0 + off);
}

static inline void axon_write32(struct axon_dev *adev, u32 off, u32 val)
{
	iowrite32(val, adev->bar0 + off);
}

int axon_chrdev_init(struct axon_dev *adev);
void axon_chrdev_cleanup(struct axon_dev *adev);
int axon_submit_vadd(struct axon_dev *adev, const s32 *src_a, const s32 *src_b,
		     s32 *dst, u32 len);

#endif /* AXON_H */
