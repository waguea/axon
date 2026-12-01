// SPDX-License-Identifier: GPL-2.0
/*
 * AXON PCIe accelerator driver - Phase 1 vertical slice.
 *
 * This phase proves the full path:
 *   CPU (driver) -> MMIO registers -> device DMA read -> VADD compute
 *   -> device DMA write -> MSI/IRQ -> CPU completion + verification.
 *
 * Key kernel APIs/concepts used:
 * - pci_driver / pci_device_id: binds driver to PCI VID:DID.
 * - pcim_enable_device / pcim_iomap_regions: managed device enable + BAR mapping.
 * - pci_set_master: required before device-issued DMA.
 * - dma_alloc_coherent: allocates physically contiguous, DMA-coherent memory;
 *   returns CPU virtual addr + dma_addr_t (device-visible bus/DMA addr).
 * - iowrite32/ioread32: MMIO accessors with ordering semantics.
 * - pci_alloc_irq_vectors / request_irq / free_irq: MSI/INTx interrupt setup.
 * - wait_event_interruptible_timeout + wake_up_interruptible: sleep/wakeup.
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/pci.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/wait.h>
#include <linux/delay.h>
#include <linux/minmax.h>

#include "axon.h"

struct axon_vadd_test {
	dma_addr_t src_a_dma;
	dma_addr_t src_b_dma;
	dma_addr_t dst_dma;
	s32 *src_a;
	s32 *src_b;
	s32 *dst;
	u32 len;
};

static irqreturn_t axon_irq_handler(int irq, void *data)
{
	struct axon_dev *adev = data;
	u32 irq_status;

	irq_status = axon_read32(adev, AXON_REG_IRQ_STATUS);
	if (!irq_status)
		return IRQ_NONE;

	/* RW1C: write bits back to clear. */
	axon_write32(adev, AXON_REG_IRQ_STATUS, irq_status);
	adev->irq_count++;
	adev->last_irq_status = irq_status;
	if (irq_status & AXON_IRQ_DONE)
		adev->cmd_done = true;
	if (irq_status & AXON_IRQ_ERR)
		adev->cmd_err = true;
	wake_up_interruptible(&adev->wq);
	return IRQ_HANDLED;
}

static int axon_setup_irqs(struct axon_dev *adev)
{
	struct pci_dev *pdev = adev->pdev;
	int nvec;
	int ret;

	nvec = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI | PCI_IRQ_INTX);
	if (nvec < 0) {
		dev_err(&pdev->dev, "pci_alloc_irq_vectors failed: %d\n", nvec);
		return nvec;
	}
	adev->irq = pci_irq_vector(pdev, 0);
	ret = request_irq(adev->irq, axon_irq_handler, 0, AXON_DRV_NAME, adev);
	if (ret) {
		dev_err(&pdev->dev, "request_irq failed: %d\n", ret);
		pci_free_irq_vectors(pdev);
		return ret;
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

static int axon_run_vadd(struct axon_dev *adev)
{
	struct pci_dev *pdev = adev->pdev;
	struct axon_vadd_test t = { .len = 16 };
	size_t bytes = t.len * sizeof(s32);
	u32 status, completion_before, completion_after;
	long wait_ret;
	u32 i;
	int ret = 0;

	t.src_a = dma_alloc_coherent(&pdev->dev, bytes, &t.src_a_dma, GFP_KERNEL);
	t.src_b = dma_alloc_coherent(&pdev->dev, bytes, &t.src_b_dma, GFP_KERNEL);
	t.dst   = dma_alloc_coherent(&pdev->dev, bytes, &t.dst_dma, GFP_KERNEL);
	if (!t.src_a || !t.src_b || !t.dst) {
		ret = -ENOMEM;
		goto out;
	}

	for (i = 0; i < t.len; i++) {
		t.src_a[i] = i * 3;
		t.src_b[i] = 1000 + i;
		t.dst[i] = -1;
	}

	completion_before = axon_read32(adev, AXON_REG_COMPLETION);
	adev->cmd_done = false;
	adev->cmd_err = false;

	/*
	 * Program command registers. Write addresses/len/op before START.
	 * The device latches these on START (single command model in Phase 1).
	 */
	axon_write32(adev, AXON_REG_SRC_A_LO, lower_32_bits(t.src_a_dma));
	axon_write32(adev, AXON_REG_SRC_A_HI, upper_32_bits(t.src_a_dma));
	axon_write32(adev, AXON_REG_SRC_B_LO, lower_32_bits(t.src_b_dma));
	axon_write32(adev, AXON_REG_SRC_B_HI, upper_32_bits(t.src_b_dma));
	axon_write32(adev, AXON_REG_DST_LO, lower_32_bits(t.dst_dma));
	axon_write32(adev, AXON_REG_DST_HI, upper_32_bits(t.dst_dma));
	axon_write32(adev, AXON_REG_LEN, t.len);
	axon_write32(adev, AXON_REG_CMD_OPCODE, AXON_OP_VADD);

	/* Ensure MMIO register writes reach device before START. */
	wmb();
	axon_write32(adev, AXON_REG_CMD_CTRL, AXON_CMD_START | AXON_CMD_IRQ_ON_DONE);

	wait_ret = wait_event_interruptible_timeout(adev->wq,
						    adev->cmd_done || adev->cmd_err,
						    msecs_to_jiffies(1000));
	status = axon_read32(adev, AXON_REG_STATUS);
	completion_after = axon_read32(adev, AXON_REG_COMPLETION);

	dev_info(&pdev->dev,
		 "vadd wait=%ld status=0x%x irq_count=%u last_irq=0x%x completion=%u->%u err=%u\n",
		 wait_ret, status, adev->irq_count, adev->last_irq_status,
		 completion_before, completion_after, axon_read32(adev, AXON_REG_ERR_DETAIL));

	if (wait_ret == 0) {
		dev_err(&pdev->dev, "VADD timeout\n");
		ret = -ETIMEDOUT;
		goto out;
	}
	if (adev->cmd_err || (status & AXON_STATUS_ERR)) {
		dev_err(&pdev->dev, "VADD device error\n");
		ret = -EIO;
		goto out;
	}

	for (i = 0; i < t.len; i++) {
		s32 expect = t.src_a[i] + t.src_b[i];
		if (t.dst[i] != expect) {
			dev_err(&pdev->dev, "VADD mismatch i=%u got=%d expect=%d\n",
				i, t.dst[i], expect);
			ret = -EIO;
			goto out;
		}
	}

	dev_info(&pdev->dev, "VADD OK (%u elements verified)\n", t.len);

out:
	if (t.src_a)
		dma_free_coherent(&pdev->dev, bytes, t.src_a, t.src_a_dma);
	if (t.src_b)
		dma_free_coherent(&pdev->dev, bytes, t.src_b, t.src_b_dma);
	if (t.dst)
		dma_free_coherent(&pdev->dev, bytes, t.dst, t.dst_dma);
	return ret;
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
	dev_info(&pdev->dev,
		 "BAR0 len=%pa magic=0x%08x version=0x%08x cap=0x%08x\n",
		 &adev->bar0_len, magic, version, cap);
	if (magic != AXON_MAGIC)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "bad magic expected=0x%08x got=0x%08x\n",
				     AXON_MAGIC, magic);

	ret = axon_setup_irqs(adev);
	if (ret)
		return ret;

	ret = axon_run_vadd(adev);
	if (ret) {
		axon_teardown_irqs(adev);
		return ret;
	}

	dev_info(&pdev->dev, "AXON probe complete\n");
	return 0;
}

static void axon_remove(struct pci_dev *pdev)
{
	struct axon_dev *adev = pci_get_drvdata(pdev);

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

module_pci_driver(axon_pci_driver);

MODULE_AUTHOR("Waguea Carine Fongang");
MODULE_DESCRIPTION("AXON PCIe accelerator driver");
MODULE_LICENSE("GPL");
