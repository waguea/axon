// SPDX-License-Identifier: GPL-2.0
/*
 * AXON PCIe accelerator driver - Phase 4: async submission and multi-outstanding
 * commands.
 *
 * The driver exposes /dev/axonX. Legacy VADD/EXEC ioctls are synchronous
 * wrappers over the async core; SUBMIT/WAIT/KICK let userspace keep multiple
 * commands in flight. DMA addresses and kernel buffers stay inside the driver.
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/pci.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/wait.h>
#include <linux/delay.h>
#include <linux/minmax.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "axon.h"

static dev_t axon_devt;
static DEFINE_IDA(axon_minor_ida);
static struct class *axon_class;
static DEFINE_MUTEX(axon_global_lock); /* protects class/devt init */

struct axon_file;

struct axon_cmd {
	struct list_head node;
	struct axon_file *owner;
	u32 tag;
	u32 opcode;
	bool done;
	bool claimed;
	int status;
	u32 err_detail;

	s32 *k_src_a;
	s32 *k_src_b;
	s32 *k_dst;
	dma_addr_t src_a_dma;
	dma_addr_t src_b_dma;
	dma_addr_t dst_dma;
	size_t a_bytes;
	size_t b_bytes;
	size_t out_bytes;
	u64 dst_user;
};

struct axon_file {
	struct axon_dev *adev;
};

static bool axon_drain_cq_locked(struct axon_dev *adev);
static void axon_drain_cq(struct axon_dev *adev);
static void axon_ring_recover(struct axon_dev *adev);

static struct axon_cmd *axon_find_cmd_locked(struct axon_dev *adev, u32 tag)
{
	struct axon_cmd *cmd;

	list_for_each_entry(cmd, &adev->cmds, node) {
		if (cmd->tag == tag)
			return cmd;
	}
	return NULL;
}

static bool axon_fail_all_locked(struct axon_dev *adev, int status)
{
	struct axon_cmd *cmd;
	bool woke = false;

	list_for_each_entry(cmd, &adev->cmds, node) {
		if (cmd->done)
			continue;
		cmd->status = status;
		cmd->err_detail = 0;
		cmd->done = true;
		woke = true;
	}
	return woke;
}

static bool axon_drain_cq_locked(struct axon_dev *adev)
{
	u32 tail;
	bool woke = false;

	if (!adev->ring_enabled || !adev->cq)
		return false;

	tail = axon_read32(adev, AXON_REG_CQ_TAIL);
	while (adev->cq_head != tail) {
		struct axon_cqe *cqe = &adev->cq[adev->cq_head % AXON_RING_SIZE];
		struct axon_cmd *cmd;

		dma_rmb();
		cmd = axon_find_cmd_locked(adev, cqe->tag);
		if (cmd) {
			cmd->status = cqe->status ? -EIO : 0;
			cmd->err_detail = cqe->err_detail;
			cmd->done = true;
			woke = true;
		} else {
			dev_warn_ratelimited(&adev->pdev->dev,
					     "axon stray cqe tag=%u status=%u\n",
					     cqe->tag, cqe->status);
		}
		adev->cq_head = (adev->cq_head + 1) % AXON_RING_SIZE;
		axon_write32(adev, AXON_REG_CQ_HEAD, adev->cq_head);
	}
	return woke;
}

static void axon_drain_cq(struct axon_dev *adev)
{
	unsigned long flags;
	bool woke;

	spin_lock_irqsave(&adev->cq_lock, flags);
	woke = axon_drain_cq_locked(adev);
	spin_unlock_irqrestore(&adev->cq_lock, flags);
	if (woke)
		wake_up_interruptible_all(&adev->async_wq);
}

static irqreturn_t axon_irq_handler(int irq, void *data)
{
	struct axon_dev *adev = data;
	u32 irq_status;

	irq_status = axon_read32(adev, AXON_REG_IRQ_STATUS);
	if (!irq_status)
		return IRQ_NONE;

	axon_write32(adev, AXON_REG_IRQ_STATUS, irq_status); /* RW1C */
	adev->irq_count++;
	adev->last_irq_status = irq_status;
	if (adev->ring_enabled)
		axon_drain_cq(adev);
	return IRQ_HANDLED;
}

static int axon_ring_init(struct axon_dev *adev)
{
	struct pci_dev *pdev = adev->pdev;

	adev->sq = dma_alloc_coherent(&pdev->dev, sizeof(*adev->sq) * AXON_RING_SIZE,
				      &adev->sq_dma, GFP_KERNEL);
	adev->cq = dma_alloc_coherent(&pdev->dev, sizeof(*adev->cq) * AXON_RING_SIZE,
				      &adev->cq_dma, GFP_KERNEL);
	if (!adev->sq || !adev->cq) {
		if (adev->sq)
			dma_free_coherent(&pdev->dev,
					  sizeof(*adev->sq) * AXON_RING_SIZE,
					  adev->sq, adev->sq_dma);
		if (adev->cq)
			dma_free_coherent(&pdev->dev,
					  sizeof(*adev->cq) * AXON_RING_SIZE,
					  adev->cq, adev->cq_dma);
		adev->sq = NULL;
		adev->cq = NULL;
		return -ENOMEM;
	}
	memset(adev->sq, 0, sizeof(*adev->sq) * AXON_RING_SIZE);
	memset(adev->cq, 0, sizeof(*adev->cq) * AXON_RING_SIZE);
	adev->sq_tail = 0;
	adev->cq_head = 0;
	adev->sq_pending = 0;

	axon_write32(adev, AXON_REG_SQ_BASE_LO, lower_32_bits(adev->sq_dma));
	axon_write32(adev, AXON_REG_SQ_BASE_HI, upper_32_bits(adev->sq_dma));
	axon_write32(adev, AXON_REG_SQ_SIZE, AXON_RING_SIZE);
	axon_write32(adev, AXON_REG_SQ_TAIL, 0);
	axon_write32(adev, AXON_REG_CQ_BASE_LO, lower_32_bits(adev->cq_dma));
	axon_write32(adev, AXON_REG_CQ_BASE_HI, upper_32_bits(adev->cq_dma));
	axon_write32(adev, AXON_REG_CQ_SIZE, AXON_RING_SIZE);
	axon_write32(adev, AXON_REG_CQ_HEAD, 0);
	axon_write32(adev, AXON_REG_QUEUE_CTRL, 2u);
	axon_write32(adev, AXON_REG_QUEUE_CTRL, 1u);
	adev->ring_enabled = true;
	dev_info(&pdev->dev, "AXON rings enabled sq=%pad cq=%pad\n", &adev->sq_dma, &adev->cq_dma);
	return 0;
}

static void axon_ring_cleanup(struct axon_dev *adev)
{
	struct pci_dev *pdev = adev->pdev;
	if (adev->ring_enabled) {
		axon_write32(adev, AXON_REG_QUEUE_CTRL, 0);
		adev->ring_enabled = false;
	}
	if (adev->sq)
		dma_free_coherent(&pdev->dev, sizeof(*adev->sq) * AXON_RING_SIZE, adev->sq, adev->sq_dma);
	if (adev->cq)
		dma_free_coherent(&pdev->dev, sizeof(*adev->cq) * AXON_RING_SIZE, adev->cq, adev->cq_dma);
	adev->sq = NULL;
	adev->cq = NULL;
}

static void axon_ring_recover(struct axon_dev *adev)
{
	unsigned long flags;
	bool woke;

	mutex_lock(&adev->cmd_lock);
	spin_lock_irqsave(&adev->cq_lock, flags);

	axon_write32(adev, AXON_REG_QUEUE_CTRL, 2u);
	adev->sq_tail = 0;
	adev->cq_head = 0;
	adev->sq_pending = 0;
	woke = axon_fail_all_locked(adev, -EIO);
	if (adev->sq)
		memset(adev->sq, 0, sizeof(*adev->sq) * AXON_RING_SIZE);
	if (adev->cq)
		memset(adev->cq, 0, sizeof(*adev->cq) * AXON_RING_SIZE);
	axon_write32(adev, AXON_REG_SQ_TAIL, 0);
	axon_write32(adev, AXON_REG_CQ_HEAD, 0);
	axon_write32(adev, AXON_REG_QUEUE_CTRL, 1u);

	spin_unlock_irqrestore(&adev->cq_lock, flags);
	mutex_unlock(&adev->cmd_lock);

	if (woke)
		wake_up_interruptible_all(&adev->async_wq);
}

static bool axon_decode_dims(u32 dims, u32 *m, u32 *k, u32 *n)
{
	*m = dims & 0x3ffu;
	*k = (dims >> 10) & 0x3ffu;
	*n = (dims >> 20) & 0x3ffu;
	return *m && *k && *n;
}

static int axon_exec_shape(u32 opcode, u32 len, u32 dims,
			   u32 *a_elems, u32 *b_elems, u32 *out_elems)
{
	u32 m, k, n;

	switch (opcode) {
	case AXON_OP_COPY:
		if (!len || len > AXON_MAX_LEN)
			return -EINVAL;
		*a_elems = len;
		*b_elems = 0;
		*out_elems = len;
		return 0;
	case AXON_OP_VADD:
		if (!len || len > AXON_MAX_LEN)
			return -EINVAL;
		*a_elems = *b_elems = *out_elems = len;
		return 0;
	case AXON_OP_DOT:
		if (!len || len > AXON_MAX_LEN)
			return -EINVAL;
		*a_elems = *b_elems = len;
		*out_elems = 1;
		return 0;
	case AXON_OP_MATMUL:
		if (!axon_decode_dims(dims, &m, &k, &n))
			return -EINVAL;
		if ((u64)m * k > AXON_MAX_LEN || (u64)k * n > AXON_MAX_LEN ||
		    (u64)m * n > AXON_MAX_LEN)
			return -EINVAL;
		*a_elems = m * k;
		*b_elems = k * n;
		*out_elems = m * n;
		return 0;
	default:
		return -EINVAL;
	}
}

static void axon_cmd_free(struct axon_dev *adev, struct axon_cmd *cmd)
{
	struct pci_dev *pdev;

	if (!cmd)
		return;
	pdev = adev->pdev;
	if (cmd->k_src_a)
		dma_free_coherent(&pdev->dev, cmd->a_bytes, cmd->k_src_a,
				  cmd->src_a_dma);
	if (cmd->k_src_b)
		dma_free_coherent(&pdev->dev, cmd->b_bytes, cmd->k_src_b,
				  cmd->src_b_dma);
	if (cmd->k_dst)
		dma_free_coherent(&pdev->dev, cmd->out_bytes, cmd->k_dst,
				  cmd->dst_dma);
	kfree(cmd);
}

static void axon_cmd_unlink_and_free(struct axon_dev *adev,
				     struct axon_cmd *cmd)
{
	unsigned long flags;

	if (!cmd)
		return;
	spin_lock_irqsave(&adev->cq_lock, flags);
	list_del(&cmd->node);
	adev->nr_cmds--;
	spin_unlock_irqrestore(&adev->cq_lock, flags);
	axon_cmd_free(adev, cmd);
}

static int axon_submit_core(struct axon_dev *adev, struct axon_file *owner,
			    u32 opcode, u32 len, u32 dims,
			    const s32 *src_a, const s32 *src_b, u64 dst_user,
			    u32 flags, struct axon_cmd **out)
{
	struct pci_dev *pdev = adev->pdev;
	struct axon_cmd *cmd;
	struct axon_sqe *sqe;
	u32 a_elems, b_elems, out_elems, slot, tag;
	unsigned long cq_flags;
	int ret;

	if (flags & ~AXON_SUBMIT_DEFER)
		return -EINVAL;

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;

	ret = axon_exec_shape(opcode, len, dims, &a_elems, &b_elems, &out_elems);
	if (ret)
		goto err_free_cmd;

	cmd->a_bytes = (size_t)a_elems * sizeof(s32);
	cmd->b_bytes = (size_t)b_elems * sizeof(s32);
	cmd->out_bytes = (size_t)out_elems * sizeof(s32);
	cmd->owner = owner;
	cmd->opcode = opcode;
	cmd->dst_user = dst_user;

	cmd->k_src_a = dma_alloc_coherent(&pdev->dev, cmd->a_bytes,
					  &cmd->src_a_dma, GFP_KERNEL);
	if (cmd->b_bytes)
		cmd->k_src_b = dma_alloc_coherent(&pdev->dev, cmd->b_bytes,
						  &cmd->src_b_dma, GFP_KERNEL);
	cmd->k_dst = dma_alloc_coherent(&pdev->dev, cmd->out_bytes,
					&cmd->dst_dma, GFP_KERNEL);
	if (!cmd->k_src_a || (cmd->b_bytes && !cmd->k_src_b) || !cmd->k_dst) {
		ret = -ENOMEM;
		goto err_free_bufs;
	}

	memcpy(cmd->k_src_a, src_a, cmd->a_bytes);
	if (cmd->b_bytes)
		memcpy(cmd->k_src_b, src_b, cmd->b_bytes);
	memset(cmd->k_dst, 0, cmd->out_bytes);

	mutex_lock(&adev->cmd_lock);
	if (!adev->ring_enabled) {
		ret = -ENODEV;
		goto err_unlock;
	}
	if (adev->sq_pending >= AXON_RING_SIZE - 1) {
		ret = -EBUSY;
		goto err_unlock;
	}

	tag = ++adev->next_tag;
	if (!tag)
		tag = ++adev->next_tag;
	cmd->tag = tag;

	slot = adev->sq_tail % AXON_RING_SIZE;
	sqe = &adev->sq[slot];
	sqe->opcode = opcode;
	sqe->flags = 0;
	sqe->len = len;
	sqe->dims = dims;
	sqe->tag = tag;
	sqe->reserved = 0;
	sqe->src_a = cmd->src_a_dma;
	sqe->src_b = cmd->src_b_dma;
	sqe->dst = cmd->dst_dma;

	spin_lock_irqsave(&adev->cq_lock, cq_flags);
	if (adev->nr_cmds >= AXON_RING_SIZE - 1) {
		spin_unlock_irqrestore(&adev->cq_lock, cq_flags);
		ret = -EBUSY;
		goto err_unlock;
	}
	list_add_tail(&cmd->node, &adev->cmds);
	adev->nr_cmds++;
	spin_unlock_irqrestore(&adev->cq_lock, cq_flags);

	axon_write32(adev, AXON_REG_CMD_CTRL, AXON_CMD_IRQ_ON_DONE);
	wmb();
	adev->sq_tail = (adev->sq_tail + 1) % AXON_RING_SIZE;
	if (flags & AXON_SUBMIT_DEFER) {
		adev->sq_pending++;
	} else {
		adev->sq_pending = 0;
		axon_write32(adev, AXON_REG_SQ_TAIL, adev->sq_tail);
	}
	mutex_unlock(&adev->cmd_lock);

	*out = cmd;
	return 0;

err_unlock:
	mutex_unlock(&adev->cmd_lock);
err_free_bufs:
	axon_cmd_free(adev, cmd);
	return ret;
err_free_cmd:
	kfree(cmd);
	return ret;
}

static int axon_wait_ctx(struct axon_dev *adev, struct axon_cmd *cmd,
			 u32 timeout_ms, u32 flags, bool interruptible)
{
	long wait_ret;

	if (!READ_ONCE(cmd->done))
		axon_drain_cq(adev);
	if (READ_ONCE(cmd->done))
		goto out;
	if (flags & AXON_WAIT_NONBLOCK)
		return -EAGAIN;
	if (!timeout_ms)
		timeout_ms = 1000;

	if (interruptible)
		wait_ret = wait_event_interruptible_timeout(
			adev->async_wq, READ_ONCE(cmd->done),
			msecs_to_jiffies(timeout_ms));
	else
		wait_ret = wait_event_timeout(adev->async_wq,
					      READ_ONCE(cmd->done),
					      msecs_to_jiffies(timeout_ms));
	if (wait_ret < 0)
		return (int)wait_ret;
	if (!READ_ONCE(cmd->done)) {
		axon_drain_cq(adev);
		if (!READ_ONCE(cmd->done)) {
			dev_err(&adev->pdev->dev,
				"axon timeout tag=%u op=%u irq=%u\n",
				cmd->tag, cmd->opcode, adev->irq_count);
			axon_write32(adev, AXON_REG_CMD_CTRL, AXON_CMD_ABORT);
			axon_ring_recover(adev);
			return -ETIMEDOUT;
		}
	}
out:
	smp_rmb();
	return cmd->status;
}

static void axon_kick(struct axon_dev *adev)
{
	mutex_lock(&adev->cmd_lock);
	if (adev->ring_enabled && adev->sq_pending) {
		wmb();
		axon_write32(adev, AXON_REG_SQ_TAIL, adev->sq_tail);
		adev->sq_pending = 0;
	}
	mutex_unlock(&adev->cmd_lock);
}

static int axon_submit_sync(struct axon_dev *adev, u32 opcode, u32 len, u32 dims,
			    const s32 *src_a, const s32 *src_b, s32 *dst)
{
	struct axon_cmd *cmd;
	int ret;

	ret = axon_submit_core(adev, NULL, opcode, len, dims, src_a, src_b, 0, 0,
			       &cmd);
	if (ret)
		return ret;

	ret = axon_wait_ctx(adev, cmd, 1000, 0, false);
	if (!ret)
		memcpy(dst, cmd->k_dst, cmd->out_bytes);
	axon_cmd_unlink_and_free(adev, cmd);
	return ret;
}

int axon_submit_vadd(struct axon_dev *adev, const s32 *src_a, const s32 *src_b,
		     s32 *dst, u32 len)
{
	return axon_submit_sync(adev, AXON_OP_VADD, len, 0, src_a, src_b, dst);
}
EXPORT_SYMBOL_GPL(axon_submit_vadd);

static long axon_ioctl_exec(struct axon_dev *adev, unsigned long arg)
{
	struct axon_exec_cmd ucmd;
	s32 *src_a = NULL, *src_b = NULL, *dst = NULL;
	u32 a_elems, b_elems, out_elems;
	size_t a_bytes, b_bytes, out_bytes;
	int ret;

	if (copy_from_user(&ucmd, (void __user *)arg, sizeof(ucmd)))
		return -EFAULT;
	if (ucmd.flags)
		return -EINVAL;
	ret = axon_exec_shape(ucmd.opcode, ucmd.len, ucmd.dims,
			      &a_elems, &b_elems, &out_elems);
	if (ret)
		return ret;

	a_bytes = (size_t)a_elems * sizeof(s32);
	b_bytes = (size_t)b_elems * sizeof(s32);
	out_bytes = (size_t)out_elems * sizeof(s32);

	src_a = memdup_user(u64_to_user_ptr(ucmd.src_a), a_bytes);
	if (IS_ERR(src_a))
		return PTR_ERR(src_a);
	if (b_elems) {
		src_b = memdup_user(u64_to_user_ptr(ucmd.src_b), b_bytes);
		if (IS_ERR(src_b)) {
			ret = PTR_ERR(src_b);
			src_b = NULL;
			goto out;
		}
	}
	dst = kzalloc(out_bytes, GFP_KERNEL);
	if (!dst) {
		ret = -ENOMEM;
		goto out;
	}

	ret = axon_submit_sync(adev, ucmd.opcode, ucmd.len, ucmd.dims,
			       src_a, src_b, dst);
	if (ret)
		goto out;
	if (copy_to_user(u64_to_user_ptr(ucmd.dst), dst, out_bytes))
		ret = -EFAULT;
out:
	kfree(src_a);
	kfree(src_b);
	kfree(dst);
	return ret;
}

static long axon_ioctl_submit(struct axon_file *afile, unsigned long arg)
{
	struct axon_dev *adev = afile->adev;
	struct axon_submit_cmd ucmd;
	struct axon_cmd *cmd = NULL;
	s32 *src_a = NULL, *src_b = NULL;
	u32 a_elems, b_elems, out_elems;
	size_t a_bytes, b_bytes;
	int ret;

	if (copy_from_user(&ucmd, (void __user *)arg, sizeof(ucmd)))
		return -EFAULT;
	if (ucmd.flags & ~AXON_SUBMIT_DEFER)
		return -EINVAL;

	ret = axon_exec_shape(ucmd.opcode, ucmd.len, ucmd.dims,
			      &a_elems, &b_elems, &out_elems);
	if (ret)
		return ret;

	a_bytes = (size_t)a_elems * sizeof(s32);
	b_bytes = (size_t)b_elems * sizeof(s32);

	src_a = memdup_user(u64_to_user_ptr(ucmd.src_a), a_bytes);
	if (IS_ERR(src_a))
		return PTR_ERR(src_a);
	if (b_elems) {
		src_b = memdup_user(u64_to_user_ptr(ucmd.src_b), b_bytes);
		if (IS_ERR(src_b)) {
			ret = PTR_ERR(src_b);
			src_b = NULL;
			goto out;
		}
	}

	ret = axon_submit_core(adev, afile, ucmd.opcode, ucmd.len, ucmd.dims,
			       src_a, src_b, ucmd.dst, ucmd.flags, &cmd);
	if (ret)
		goto out;

	ucmd.tag = cmd->tag;
	if (copy_to_user((void __user *)arg, &ucmd, sizeof(ucmd))) {
		axon_wait_ctx(adev, cmd, 1000, 0, false);
		axon_cmd_unlink_and_free(adev, cmd);
		ret = -EFAULT;
	}
out:
	kfree(src_a);
	kfree(src_b);
	return ret;
}

static long axon_ioctl_wait(struct axon_file *afile, unsigned long arg)
{
	struct axon_dev *adev = afile->adev;
	struct axon_wait_cmd ucmd;
	struct axon_cmd *cmd;
	unsigned long flags;
	int ret;

	if (copy_from_user(&ucmd, (void __user *)arg, sizeof(ucmd)))
		return -EFAULT;
	if (ucmd.flags & ~AXON_WAIT_NONBLOCK)
		return -EINVAL;
	if (ucmd.tag > 0xffffffffULL)
		return -EINVAL;

	spin_lock_irqsave(&adev->cq_lock, flags);
	cmd = axon_find_cmd_locked(adev, (u32)ucmd.tag);
	if (!cmd || cmd->owner != afile || cmd->claimed) {
		spin_unlock_irqrestore(&adev->cq_lock, flags);
		return -EINVAL;
	}
	cmd->claimed = true;
	spin_unlock_irqrestore(&adev->cq_lock, flags);

	ret = axon_wait_ctx(adev, cmd, ucmd.timeout_ms, ucmd.flags, true);
	if (ret == -EAGAIN || ret == -ERESTARTSYS) {
		spin_lock_irqsave(&adev->cq_lock, flags);
		cmd->claimed = false;
		spin_unlock_irqrestore(&adev->cq_lock, flags);
		return ret;
	}

	ucmd.status = ret;
	ucmd.err_detail = cmd->err_detail;
	if (ret == 0 && cmd->dst_user &&
	    copy_to_user(u64_to_user_ptr(cmd->dst_user), cmd->k_dst,
			 cmd->out_bytes))
		ret = -EFAULT;

	axon_cmd_unlink_and_free(adev, cmd);
	if (ret == -EFAULT)
		return -EFAULT;
	if (copy_to_user((void __user *)arg, &ucmd, sizeof(ucmd)))
		return -EFAULT;
	return 0;
}

static long axon_ioctl_kick(struct axon_file *afile)
{
	axon_kick(afile->adev);
	return 0;
}

static long axon_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct axon_file *afile = file->private_data;
	struct axon_dev *adev;
	struct axon_vadd_cmd ucmd;
	struct axon_info info;
	s32 *src_a = NULL, *src_b = NULL, *dst = NULL;
	size_t bytes;
	int ret;

	if (!afile)
		return -ENODEV;
	adev = afile->adev;

	switch (cmd) {
	case AXON_IOCTL_VADD:
		if (copy_from_user(&ucmd, (void __user *)arg, sizeof(ucmd)))
			return -EFAULT;
		if (ucmd.flags != 0 || ucmd.len == 0 || ucmd.len > AXON_MAX_LEN)
			return -EINVAL;

		bytes = ucmd.len * sizeof(s32);
		src_a = memdup_user(u64_to_user_ptr(ucmd.src_a), bytes);
		if (IS_ERR(src_a))
			return PTR_ERR(src_a);
		src_b = memdup_user(u64_to_user_ptr(ucmd.src_b), bytes);
		if (IS_ERR(src_b)) {
			ret = PTR_ERR(src_b);
			goto out;
		}
		dst = kzalloc(bytes, GFP_KERNEL);
		if (!dst) {
			ret = -ENOMEM;
			goto out;
		}

		ret = axon_submit_vadd(adev, src_a, src_b, dst, ucmd.len);
		if (ret)
			goto out;
		if (copy_to_user(u64_to_user_ptr(ucmd.dst), dst, bytes))
			ret = -EFAULT;
		break;
	case AXON_IOCTL_EXEC:
		return axon_ioctl_exec(adev, arg);
	case AXON_IOCTL_GET_INFO:
		info.version = axon_read32(adev, AXON_REG_VERSION);
		info.caps = axon_read32(adev, AXON_REG_CAP);
		info.max_len = AXON_MAX_LEN;
		info.ring_size = adev->ring_enabled ? AXON_RING_SIZE : 0;
		if (copy_to_user((void __user *)arg, &info, sizeof(info)))
			return -EFAULT;
		return 0;
	case AXON_IOCTL_SUBMIT:
		return axon_ioctl_submit(afile, arg);
	case AXON_IOCTL_WAIT:
		return axon_ioctl_wait(afile, arg);
	case AXON_IOCTL_KICK:
		return axon_ioctl_kick(afile);
	default:
		return -ENOTTY;
	}
out:
	kfree(src_a);
	kfree(src_b);
	kfree(dst);
	return ret;
}

static int axon_open(struct inode *inode, struct file *file)
{
	struct axon_dev *adev = container_of(inode->i_cdev, struct axon_dev, cdev);
	struct axon_file *afile;

	afile = kzalloc(sizeof(*afile), GFP_KERNEL);
	if (!afile)
		return -ENOMEM;
	afile->adev = adev;
	file->private_data = afile;
	return 0;
}

static int axon_release(struct inode *inode, struct file *file)
{
	struct axon_file *afile = file->private_data;
	struct axon_dev *adev;
	struct axon_cmd *cmd, *tmp;
	LIST_HEAD(dead);
	unsigned long flags;

	if (!afile)
		return 0;
	adev = afile->adev;

	axon_drain_cq(adev);
	for (;;) {
		struct axon_cmd *target = NULL;

		spin_lock_irqsave(&adev->cq_lock, flags);
		list_for_each_entry(cmd, &adev->cmds, node) {
			if (cmd->owner == afile && !cmd->done) {
				target = cmd;
				break;
			}
		}
		spin_unlock_irqrestore(&adev->cq_lock, flags);
		if (!target)
			break;
		/*
		 * A deferred command may still be sitting in the SQ. Dispatch
		 * it before freeing buffers; a true hang is recovered by the
		 * normal timeout path.
		 */
		axon_kick(adev);
		axon_wait_ctx(adev, target, 1000, 0, false);
	}

	spin_lock_irqsave(&adev->cq_lock, flags);
	list_for_each_entry_safe(cmd, tmp, &adev->cmds, node) {
		if (cmd->owner == afile) {
			list_move(&cmd->node, &dead);
			adev->nr_cmds--;
		}
	}
	spin_unlock_irqrestore(&adev->cq_lock, flags);

	list_for_each_entry_safe(cmd, tmp, &dead, node) {
		list_del(&cmd->node);
		axon_cmd_free(adev, cmd);
	}
	kfree(afile);
	file->private_data = NULL;
	return 0;
}

static const struct file_operations axon_fops = {
	.owner = THIS_MODULE,
	.open = axon_open,
	.release = axon_release,
	.unlocked_ioctl = axon_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

int axon_chrdev_init(struct axon_dev *adev)
{
	int ret, minor;

	mutex_lock(&axon_global_lock);
	if (!axon_class) {
		axon_class = class_create(AXON_DRV_NAME);
		if (IS_ERR(axon_class)) {
			ret = PTR_ERR(axon_class);
			axon_class = NULL;
			mutex_unlock(&axon_global_lock);
			return ret;
		}
		ret = alloc_chrdev_region(&axon_devt, 0, 8, AXON_DRV_NAME);
		if (ret) {
			class_destroy(axon_class);
			axon_class = NULL;
			mutex_unlock(&axon_global_lock);
			return ret;
		}
	}
	mutex_unlock(&axon_global_lock);

	minor = ida_alloc_max(&axon_minor_ida, 7, GFP_KERNEL);
	if (minor < 0)
		return minor;
	adev->devt = MKDEV(MAJOR(axon_devt), minor);
	cdev_init(&adev->cdev, &axon_fops);
	adev->cdev.owner = THIS_MODULE;
	ret = cdev_add(&adev->cdev, adev->devt, 1);
	if (ret) {
		ida_free(&axon_minor_ida, minor);
		return ret;
	}
	adev->chrdev = device_create(axon_class, &adev->pdev->dev, adev->devt, NULL,
				     "axon%d", minor);
	if (IS_ERR(adev->chrdev)) {
		ret = PTR_ERR(adev->chrdev);
		adev->chrdev = NULL;
		cdev_del(&adev->cdev);
		ida_free(&axon_minor_ida, minor);
		return ret;
	}
	dev_info(&adev->pdev->dev, "created /dev/axon%d\n", minor);
	return 0;
}

void axon_chrdev_cleanup(struct axon_dev *adev)
{
	if (adev->chrdev) {
		device_destroy(axon_class, adev->devt);
		cdev_del(&adev->cdev);
		ida_free(&axon_minor_ida, MINOR(adev->devt));
		adev->chrdev = NULL;
	}
}

static int axon_setup_irqs(struct axon_dev *adev)
{
	struct pci_dev *pdev = adev->pdev;
	int nvec, ret;

	nvec = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI | PCI_IRQ_INTX);
	if (nvec < 0)
		return dev_err_probe(&pdev->dev, nvec, "pci_alloc_irq_vectors failed\n");
	adev->irq = pci_irq_vector(pdev, 0);
	ret = request_irq(adev->irq, axon_irq_handler, 0, AXON_DRV_NAME, adev);
	if (ret) {
		pci_free_irq_vectors(pdev);
		return dev_err_probe(&pdev->dev, ret, "request_irq failed\n");
	}
	axon_write32(adev, AXON_REG_IRQ_MASK, AXON_IRQ_DONE | AXON_IRQ_ERR);
	dev_info(&pdev->dev, "irq=%d msi=%d\n", adev->irq, pdev->msi_enabled);
	return 0;
}

static void axon_teardown_irqs(struct axon_dev *adev)
{
	axon_write32(adev, AXON_REG_IRQ_MASK, 0);
	axon_write32(adev, AXON_REG_IRQ_STATUS, AXON_IRQ_DONE | AXON_IRQ_ERR);
	free_irq(adev->irq, adev);
	pci_free_irq_vectors(adev->pdev);
}

static int axon_run_selftests(struct axon_dev *adev)
{
	u32 i, row, col, idx, dims;
	s32 a[16], b[16], out[16];
	s32 ma[9], mb[9], mout[9], expect;
	int ret;

	for (i = 0; i < 16; i++) { a[i] = i * 3; b[i] = 1000 + i; out[i] = -1; }
	ret = axon_submit_sync(adev, AXON_OP_VADD, 16, 0, a, b, out);
	if (ret)
		return ret;
	for (i = 0; i < 16; i++) {
		if (out[i] != a[i] + b[i]) {
			dev_err(&adev->pdev->dev, "selftest VADD mismatch i=%u got=%d\n",
				i, out[i]);
			return -EIO;
		}
	}

	for (i = 0; i < 16; i++) out[i] = -1;
	ret = axon_submit_sync(adev, AXON_OP_COPY, 16, 0, a, NULL, out);
	if (ret)
		return ret;
	for (i = 0; i < 16; i++) {
		if (out[i] != a[i]) {
			dev_err(&adev->pdev->dev, "selftest COPY mismatch i=%u got=%d\n",
				i, out[i]);
			return -EIO;
		}
	}

	expect = 0;
	for (i = 0; i < 16; i++)
		expect += a[i] * b[i];
	ret = axon_submit_sync(adev, AXON_OP_DOT, 16, 0, a, b, out);
	if (ret)
		return ret;
	if (out[0] != expect) {
		dev_err(&adev->pdev->dev, "selftest DOT mismatch got=%d expect=%d\n",
			out[0], expect);
		return -EIO;
	}

	for (i = 0; i < 9; i++) { ma[i] = i + 1; mb[i] = 10 * (i + 1); mout[i] = -1; }
	dims = 3 | (3u << 10) | (3u << 20);
	ret = axon_submit_sync(adev, AXON_OP_MATMUL, 0, dims, ma, mb, mout);
	if (ret)
		return ret;
	for (row = 0; row < 3; row++) {
		for (col = 0; col < 3; col++) {
			expect = 0;
			for (idx = 0; idx < 3; idx++)
				expect += ma[row * 3 + idx] * mb[idx * 3 + col];
			if (mout[row * 3 + col] != expect) {
				dev_err(&adev->pdev->dev,
					"selftest MATMUL mismatch row=%u col=%u got=%d expect=%d\n",
					row, col, mout[row * 3 + col], expect);
				return -EIO;
			}
		}
	}

	{
		struct axon_cmd *c1 = NULL, *c2 = NULL;
		int ret2;

		ret = axon_submit_core(adev, NULL, AXON_OP_VADD, 16, 0, a, b, 0,
				       AXON_SUBMIT_DEFER, &c1);
		if (ret)
			return ret;
		ret = axon_submit_core(adev, NULL, AXON_OP_COPY, 16, 0, a, NULL, 0,
				       AXON_SUBMIT_DEFER, &c2);
		if (ret) {
			axon_cmd_unlink_and_free(adev, c1);
			return ret;
		}
		axon_kick(adev);
		ret2 = axon_wait_ctx(adev, c1, 1000, 0, false);
		ret = axon_wait_ctx(adev, c2, 1000, 0, false);
		if (!ret2 && !ret) {
			for (i = 0; i < 16; i++) {
				if (c1->k_dst[i] != a[i] + b[i] ||
				    c2->k_dst[i] != a[i]) {
					ret = -EIO;
					break;
				}
			}
		} else {
			ret = ret2 ? ret2 : ret;
		}
		axon_cmd_unlink_and_free(adev, c1);
		axon_cmd_unlink_and_free(adev, c2);
		if (ret) {
			dev_err(&adev->pdev->dev, "selftest ASYNC mismatch\n");
			return ret;
		}
	}

	dev_info(&adev->pdev->dev,
		 "AXON selftests VADD/COPY/DOT/MATMUL/ASYNC OK\n");
	return 0;
}

static int axon_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct axon_dev *adev;
	int ret;
	u32 magic, version, cap;

	dev_info(&pdev->dev, "probing AXON device %04x:%04x\n",
		 pdev->vendor, pdev->device);

	adev = devm_kzalloc(&pdev->dev, sizeof(*adev), GFP_KERNEL);
	if (!adev)
		return -ENOMEM;
	adev->pdev = pdev;
	init_waitqueue_head(&adev->async_wq);
	mutex_init(&adev->cmd_lock);
	spin_lock_init(&adev->cq_lock);
	INIT_LIST_HEAD(&adev->cmds);
	pci_set_drvdata(pdev, adev);

	ret = pcim_enable_device(pdev);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "pcim_enable_device failed\n");
	ret = pcim_iomap_regions(pdev, BIT(0), AXON_DRV_NAME);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "pcim_iomap_regions(BAR0) failed\n");
	adev->bar0 = pcim_iomap_table(pdev)[0];
	if (!adev->bar0)
		return -ENOMEM;
	adev->bar0_len = pci_resource_len(pdev, 0);
	pci_set_master(pdev);
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret) {
		ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
		if (ret)
			return dev_err_probe(&pdev->dev, ret, "DMA mask failed\n");
	}

	magic = axon_read32(adev, AXON_REG_ID);
	version = axon_read32(adev, AXON_REG_VERSION);
	cap = axon_read32(adev, AXON_REG_CAP);
	dev_info(&pdev->dev, "BAR0 len=%pa magic=0x%08x version=0x%08x cap=0x%08x\n",
		 &adev->bar0_len, magic, version, cap);
	if (magic != AXON_MAGIC)
		return dev_err_probe(&pdev->dev, -ENODEV, "bad magic\n");

	ret = axon_setup_irqs(adev);
	if (ret)
		return ret;
	ret = axon_ring_init(adev);
	if (ret) {
		axon_teardown_irqs(adev);
		return ret;
	}
	ret = axon_run_selftests(adev);
	if (ret) {
		axon_ring_cleanup(adev);
		axon_teardown_irqs(adev);
		return ret;
	}
	ret = axon_chrdev_init(adev);
	if (ret) {
		axon_ring_cleanup(adev);
		axon_teardown_irqs(adev);
		return ret;
	}

	dev_info(&pdev->dev, "AXON probe complete\n");
	return 0;
}

static void axon_remove(struct pci_dev *pdev)
{
	struct axon_dev *adev = pci_get_drvdata(pdev);

	if (!adev)
		return;
	axon_chrdev_cleanup(adev);
	axon_ring_cleanup(adev);
	if (adev->irq)
		axon_teardown_irqs(adev);
	dev_info(&pdev->dev, "AXON remove\n");
}

static const struct pci_device_id axon_pci_ids[] = {
	{ PCI_DEVICE(AXON_VENDOR_ID, AXON_DEVICE_ID) },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(pci, axon_pci_ids);

static struct pci_driver axon_pci_driver = {
	.name = AXON_DRV_NAME,
	.id_table = axon_pci_ids,
	.probe = axon_probe,
	.remove = axon_remove,
};

static int __init axon_module_init(void)
{
	return pci_register_driver(&axon_pci_driver);
}

static void __exit axon_module_exit(void)
{
	pci_unregister_driver(&axon_pci_driver);
	mutex_lock(&axon_global_lock);
	if (axon_class) {
		unregister_chrdev_region(axon_devt, 8);
		class_destroy(axon_class);
		axon_class = NULL;
	}
	mutex_unlock(&axon_global_lock);
}

module_init(axon_module_init);
module_exit(axon_module_exit);

MODULE_AUTHOR("Waguea Carine Fongang");
MODULE_DESCRIPTION("AXON PCIe accelerator driver");
MODULE_LICENSE("GPL");
