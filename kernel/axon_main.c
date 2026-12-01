// SPDX-License-Identifier: GPL-2.0
/*
 * AXON PCIe accelerator driver - Phase 2: /dev/axonX + ioctl VADD submission.
 *
 * The driver now exposes a char device. Userspace submits VADD via ioctl;
 * kernel copies buffers, programs MMIO/DMA, waits for MSI completion, copies
 * result back. This keeps the unsafe DMA addresses inside the kernel.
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
#include <linux/uaccess.h>

#include "axon.h"

static dev_t axon_devt;
static DEFINE_IDA(axon_minor_ida);
static struct class *axon_class;
static DEFINE_MUTEX(axon_global_lock); /* protects class/devt init */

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
	if (irq_status & AXON_IRQ_DONE)
		adev->cmd_done = true;
	if (irq_status & AXON_IRQ_ERR)
		adev->cmd_err = true;
	wake_up_interruptible(&adev->wq);
	return IRQ_HANDLED;
}

static int axon_ring_init(struct axon_dev *adev)
{
	struct pci_dev *pdev = adev->pdev;

	adev->sq = dma_alloc_coherent(&pdev->dev, sizeof(*adev->sq) * AXON_RING_SIZE,
				      &adev->sq_dma, GFP_KERNEL);
	adev->cq = dma_alloc_coherent(&pdev->dev, sizeof(*adev->cq) * AXON_RING_SIZE,
				      &adev->cq_dma, GFP_KERNEL);
	if (!adev->sq || !adev->cq)
		return -ENOMEM;
	memset(adev->sq, 0, sizeof(*adev->sq) * AXON_RING_SIZE);
	memset(adev->cq, 0, sizeof(*adev->cq) * AXON_RING_SIZE);
	adev->sq_tail = 0;
	adev->cq_head = 0;

	axon_write32(adev, AXON_REG_SQ_BASE_LO, lower_32_bits(adev->sq_dma));
	axon_write32(adev, AXON_REG_SQ_BASE_HI, upper_32_bits(adev->sq_dma));
	axon_write32(adev, AXON_REG_SQ_SIZE, AXON_RING_SIZE);
	axon_write32(adev, AXON_REG_SQ_TAIL, 0);
	axon_write32(adev, AXON_REG_CQ_BASE_LO, lower_32_bits(adev->cq_dma));
	axon_write32(adev, AXON_REG_CQ_BASE_HI, upper_32_bits(adev->cq_dma));
	axon_write32(adev, AXON_REG_CQ_SIZE, AXON_RING_SIZE);
	axon_write32(adev, AXON_REG_CQ_HEAD, 0);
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

static int axon_submit_vadd_ring(struct axon_dev *adev, const s32 *src_a, const s32 *src_b,
				 s32 *dst, u32 len)
{
	struct pci_dev *pdev = adev->pdev;
	dma_addr_t src_a_dma = 0, src_b_dma = 0, dst_dma = 0;
	s32 *k_src_a = NULL, *k_src_b = NULL, *k_dst = NULL;
	size_t bytes = len * sizeof(s32);
	struct axon_sqe *sqe;
	struct axon_cqe *cqe;
	u32 slot, tag;
	long wait_ret;
	int ret = 0;

	k_src_a = dma_alloc_coherent(&pdev->dev, bytes, &src_a_dma, GFP_KERNEL);
	k_src_b = dma_alloc_coherent(&pdev->dev, bytes, &src_b_dma, GFP_KERNEL);
	k_dst   = dma_alloc_coherent(&pdev->dev, bytes, &dst_dma, GFP_KERNEL);
	if (!k_src_a || !k_src_b || !k_dst) { ret = -ENOMEM; goto out; }
	memcpy(k_src_a, src_a, bytes);
	memcpy(k_src_b, src_b, bytes);
	memset(k_dst, 0, bytes);

	mutex_lock(&adev->cmd_lock);
	slot = adev->sq_tail % AXON_RING_SIZE;
	tag = adev->sq_tail + 1;
	sqe = &adev->sq[slot];
	sqe->opcode = AXON_OP_VADD;
	sqe->flags = 0;
	sqe->len = len;
	sqe->tag = tag;
	sqe->src_a = src_a_dma;
	sqe->src_b = src_b_dma;
	sqe->dst = dst_dma;
	adev->cmd_done = false;
	adev->cmd_err = false;
	axon_write32(adev, AXON_REG_CMD_CTRL, AXON_CMD_IRQ_ON_DONE);
	wmb();
	adev->sq_tail = (adev->sq_tail + 1) % AXON_RING_SIZE;
	axon_write32(adev, AXON_REG_SQ_TAIL, adev->sq_tail); /* doorbell */

	wait_ret = wait_event_interruptible_timeout(adev->wq,
						    adev->cmd_done || adev->cmd_err,
						    msecs_to_jiffies(1000));
	if (wait_ret < 0) { ret = (int)wait_ret; mutex_unlock(&adev->cmd_lock); goto out; }
	cqe = &adev->cq[adev->cq_head % AXON_RING_SIZE];
	if (wait_ret == 0) {
		dev_err(&pdev->dev, "ring timeout tag=%u sq_tail=%u cq_head=%u cqe.tag=%u cqe.status=%u irq=%u\n",
			tag, adev->sq_tail, adev->cq_head, cqe->tag, cqe->status, adev->irq_count);
		ret = -ETIMEDOUT; mutex_unlock(&adev->cmd_lock); goto out;
	}
	if (cqe->tag != tag || cqe->status != 0) {
		dev_err(&pdev->dev, "ring cqe bad tag=%u got=%u status=%u\n", tag, cqe->tag, cqe->status);
		ret = -EIO;
		mutex_unlock(&adev->cmd_lock);
		goto out;
	}
	adev->cq_head = (adev->cq_head + 1) % AXON_RING_SIZE;
	axon_write32(adev, AXON_REG_CQ_HEAD, adev->cq_head);
	mutex_unlock(&adev->cmd_lock);
	memcpy(dst, k_dst, bytes);
out:
	if (k_src_a) dma_free_coherent(&pdev->dev, bytes, k_src_a, src_a_dma);
	if (k_src_b) dma_free_coherent(&pdev->dev, bytes, k_src_b, src_b_dma);
	if (k_dst) dma_free_coherent(&pdev->dev, bytes, k_dst, dst_dma);
	return ret;
}

int axon_submit_vadd(struct axon_dev *adev, const s32 *src_a, const s32 *src_b,
		     s32 *dst, u32 len)
{
	struct pci_dev *pdev = adev->pdev;
	dma_addr_t src_a_dma = 0, src_b_dma = 0, dst_dma = 0;
	s32 *k_src_a = NULL, *k_src_b = NULL, *k_dst = NULL;
	size_t bytes = len * sizeof(s32);
	u32 status, completion_before, completion_after, i;
	long wait_ret;
	int ret = 0;

	if (len == 0 || len > AXON_MAX_LEN)
		return -EINVAL;
	if (adev->ring_enabled)
		return axon_submit_vadd_ring(adev, src_a, src_b, dst, len);

	k_src_a = dma_alloc_coherent(&pdev->dev, bytes, &src_a_dma, GFP_KERNEL);
	k_src_b = dma_alloc_coherent(&pdev->dev, bytes, &src_b_dma, GFP_KERNEL);
	k_dst   = dma_alloc_coherent(&pdev->dev, bytes, &dst_dma, GFP_KERNEL);
	if (!k_src_a || !k_src_b || !k_dst) {
		ret = -ENOMEM;
		goto out;
	}

	memcpy(k_src_a, src_a, bytes);
	memcpy(k_src_b, src_b, bytes);
	memset(k_dst, 0, bytes);

	mutex_lock(&adev->cmd_lock);
	completion_before = axon_read32(adev, AXON_REG_COMPLETION);
	adev->cmd_done = false;
	adev->cmd_err = false;

	axon_write32(adev, AXON_REG_SRC_A_LO, lower_32_bits(src_a_dma));
	axon_write32(adev, AXON_REG_SRC_A_HI, upper_32_bits(src_a_dma));
	axon_write32(adev, AXON_REG_SRC_B_LO, lower_32_bits(src_b_dma));
	axon_write32(adev, AXON_REG_SRC_B_HI, upper_32_bits(src_b_dma));
	axon_write32(adev, AXON_REG_DST_LO, lower_32_bits(dst_dma));
	axon_write32(adev, AXON_REG_DST_HI, upper_32_bits(dst_dma));
	axon_write32(adev, AXON_REG_LEN, len);
	axon_write32(adev, AXON_REG_CMD_OPCODE, AXON_OP_VADD);
	wmb();
	axon_write32(adev, AXON_REG_CMD_CTRL, AXON_CMD_START | AXON_CMD_IRQ_ON_DONE);

	wait_ret = wait_event_interruptible_timeout(adev->wq,
						    adev->cmd_done || adev->cmd_err,
						    msecs_to_jiffies(1000));
	status = axon_read32(adev, AXON_REG_STATUS);
	completion_after = axon_read32(adev, AXON_REG_COMPLETION);
	if (wait_ret < 0) {
		ret = (int)wait_ret;
		mutex_unlock(&adev->cmd_lock);
		goto out;
	}
	if (wait_ret == 0) {
		dev_err(&pdev->dev, "VADD timeout len=%u status=0x%x\n", len, status);
		ret = -ETIMEDOUT;
		mutex_unlock(&adev->cmd_lock);
		goto out;
	}
	if (adev->cmd_err || (status & AXON_STATUS_ERR)) {
		dev_err(&pdev->dev, "VADD device error len=%u status=0x%x err=%u\n",
			len, status, axon_read32(adev, AXON_REG_ERR_DETAIL));
		ret = -EIO;
		mutex_unlock(&adev->cmd_lock);
		goto out;
	}
	if (completion_after != completion_before + 1) {
		dev_err(&pdev->dev, "VADD completion mismatch %u->%u\n",
			completion_before, completion_after);
		ret = -EIO;
		mutex_unlock(&adev->cmd_lock);
		goto out;
	}
	mutex_unlock(&adev->cmd_lock);

	for (i = 0; i < len; i++) {
		s32 expect = src_a[i] + src_b[i];
		if (k_dst[i] != expect) {
			dev_err(&pdev->dev, "VADD mismatch i=%u got=%d expect=%d\n",
				i, k_dst[i], expect);
			ret = -EIO;
			goto out;
		}
	}
	memcpy(dst, k_dst, bytes);

out:
	if (k_src_a)
		dma_free_coherent(&pdev->dev, bytes, k_src_a, src_a_dma);
	if (k_src_b)
		dma_free_coherent(&pdev->dev, bytes, k_src_b, src_b_dma);
	if (k_dst)
		dma_free_coherent(&pdev->dev, bytes, k_dst, dst_dma);
	return ret;
}
EXPORT_SYMBOL_GPL(axon_submit_vadd);

static long axon_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct axon_dev *adev = file->private_data;
	struct axon_vadd_cmd ucmd;
	s32 *src_a = NULL, *src_b = NULL, *dst = NULL;
	size_t bytes;
	int ret;

	if (cmd != AXON_IOCTL_VADD)
		return -ENOTTY;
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
out:
	kfree(src_a);
	kfree(src_b);
	kfree(dst);
	return ret;
}

static int axon_open(struct inode *inode, struct file *file)
{
	struct axon_dev *adev = container_of(inode->i_cdev, struct axon_dev, cdev);
	file->private_data = adev;
	return 0;
}

static const struct file_operations axon_fops = {
	.owner = THIS_MODULE,
	.open = axon_open,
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
	u32 i;
	s32 a[16], b[16], out[16];
	int ret;

	for (i = 0; i < 16; i++) { a[i] = i * 3; b[i] = 1000 + i; out[i] = -1; }
	ret = axon_submit_vadd(adev, a, b, out, 16);
	if (ret)
		return ret;
	for (i = 0; i < 16; i++)
		if (out[i] != a[i] + b[i])
			return -EIO;
	dev_info(&adev->pdev->dev, "AXON selftest VADD OK\n");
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
	init_waitqueue_head(&adev->wq);
	mutex_init(&adev->cmd_lock);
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

	axon_chrdev_cleanup(adev);
	axon_ring_cleanup(adev);
	if (adev && adev->irq)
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
