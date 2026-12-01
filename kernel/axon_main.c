// SPDX-License-Identifier: GPL-2.0
/*
 * AXON PCIe accelerator driver - Phase 1 minimal probe.
 *
 * Architecture notes (Phase 1.3):
 * - Linux represents PCI devices as struct pci_dev. A pci_driver binds by
 *   vendor/device ID table; when the PCI core enumerates a matching device it
 *   calls .probe().
 * - probe() must enable the device, request MMIO/IO regions (so the kernel
 *   knows we own them), set bus mastering if the device will DMA, then map BARs
 *   with pci_iomap()/pcim_iomap().
 * - MMIO is not normal memory: use readl/writel/ioread32/iowrite32, not plain
 *   loads/stores. On ARM64, ioread32/iowrite32 include the required ordering
 *   for device access.
 * - We use devm_/pcim_ managed helpers where possible so remove/error paths are
 *   simpler; explicit cleanup is still shown in comments for teaching.
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/pci.h>

#include "axon.h"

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
	pci_set_drvdata(pdev, adev);

	/* Enable device: wakes it, allocates resources, makes BARs accessible. */
	ret = pcim_enable_device(pdev);
	if (ret) {
		dev_err(&pdev->dev, "pcim_enable_device failed: %d\n", ret);
		return ret;
	}

	/*
	 * Request MMIO/IO regions. This prevents other drivers from claiming the
	 * same PCI BAR regions. pcim_ variant ties lifetime to the device.
	 */
	ret = pcim_iomap_regions(pdev, BIT(0), AXON_DRV_NAME);
	if (ret) {
		dev_err(&pdev->dev, "pcim_iomap_regions(BAR0) failed: %d\n", ret);
		return ret;
	}

	adev->bar0 = pcim_iomap_table(pdev)[0];
	if (!adev->bar0) {
		dev_err(&pdev->dev, "BAR0 iomap failed\n");
		return -ENOMEM;
	}
	adev->bar0_len = pci_resource_len(pdev, 0);

	/*
	 * Bus mastering lets the device issue DMA transactions. Required before
	 * any DMA command in later phases; enabling early is harmless.
	 */
	pci_set_master(pdev);

	magic = axon_read32(adev, AXON_REG_ID);
	version = axon_read32(adev, AXON_REG_VERSION);
	cap = axon_read32(adev, AXON_REG_CAP);

	dev_info(&pdev->dev,
		 "BAR0 len=%pa magic=0x%08x version=0x%08x cap=0x%08x\n",
		 &adev->bar0_len, magic, version, cap);

	if (magic != AXON_MAGIC) {
		dev_err(&pdev->dev, "bad magic: expected 0x%08x got 0x%08x\n",
			AXON_MAGIC, magic);
		return -ENODEV;
	}

	dev_info(&pdev->dev, "AXON probe complete\n");
	return 0;
}

static void axon_remove(struct pci_dev *pdev)
{
	/*
	 * pcim/devm resources are released automatically after remove returns.
	 * Later phases will explicitly quiesce DMA/IRQs before returning.
	 */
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
