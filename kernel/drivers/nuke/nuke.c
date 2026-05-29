// SPDX-License-Identifier: GPL-2.0
/*
 * Nuclear Launch Device Driver
 *
 * Drives the QEMU "nuke" PCI device (1234:11e9).
 * Exposes /dev/nuke0 as a misc character device.
 *
 * Usage:
 *   fd = open("/dev/nuke0", O_RDWR);
 *   write(fd, payload, len);           // load payload
 *   ioctl(fd, NUKE_SET_COUNTDOWN, 3);  // set countdown
 *   ioctl(fd, NUKE_ARM);               // arm the device
 *   ioctl(fd, NUKE_LAUNCH);            // launch!
 *   read(fd, &result, sizeof(u32));    // wait for result
 *   close(fd);
 */

#include <linux/module.h>
#include <linux/pci.h>
#include <linux/miscdevice.h>
#include <linux/interrupt.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include <linux/wait.h>
#include <linux/uaccess.h>
#include <linux/slab.h>

/* ================================================================
 *  MMIO register offsets and bit definitions
 *  (must match QEMU hw/misc/nuke.c)
 * ================================================================ */

#define NUKE_REG_IDENT        0x00
#define NUKE_REG_STATUS       0x04
#define NUKE_REG_COMMAND      0x08
#define NUKE_REG_IRQ_STATUS   0x0C
#define NUKE_REG_DMA_ADDR     0x10
#define NUKE_REG_DMA_LEN      0x18
#define NUKE_REG_RESULT       0x1C
#define NUKE_REG_COUNTDOWN    0x20
#define NUKE_REG_IRQ_RAISE    0x60
#define NUKE_REG_IRQ_ACK      0x64

#define NUKE_IDENT            0x4E554B45 /* "NUKE" */

/* Status bits (0x04) */
#define NUKE_STATUS_ARMED     BIT(0)
#define NUKE_STATUS_COUNTING  BIT(1)
#define NUKE_STATUS_DONE      BIT(2)
#define NUKE_STATUS_ABORTED   BIT(3)

/* Command bits (0x08) */
#define NUKE_CMD_ARM          BIT(0)
#define NUKE_CMD_LAUNCH       BIT(1)
#define NUKE_CMD_ABORT        BIT(2)
#define NUKE_CMD_IEN          BIT(3)

/* IRQ status bits (0x0C) */
#define NUKE_IRQ_COMPLETE     BIT(0)
#define NUKE_IRQ_ABORTED      BIT(1)

/* DMA constants */
#define NUKE_DMA_BUF_SIZE     4096

/* PCI vendor ID — QEMU uses 0x1234 */
#define NUKE_VENDOR_ID         0x1234

/* ================================================================
 *  ioctl definitions
 * ================================================================ */

#define NUKE_IOCTL_MAGIC      'N'
#define NUKE_ARM               _IO(NUKE_IOCTL_MAGIC, 1)
#define NUKE_LAUNCH            _IO(NUKE_IOCTL_MAGIC, 2)
#define NUKE_ABORT             _IO(NUKE_IOCTL_MAGIC, 3)
#define NUKE_SET_COUNTDOWN    _IOW(NUKE_IOCTL_MAGIC, 4, __u32)
#define NUKE_GET_STATUS       _IOR(NUKE_IOCTL_MAGIC, 5, __u32)

/* ================================================================
 *  Per-device state
 * ================================================================ */

struct nuke_dev {
	struct pci_dev *pdev;
	void __iomem *mmio;
	int irq;

	/* DMA buffer */
	void *dma_cpu;
	dma_addr_t dma_bus;
	size_t payload_len;

	/* Result storage */
	u32 result;

	/* Synchronization */
	wait_queue_head_t wq;
	bool complete;
	u32 launch_status; /* NUKE_STATUS_DONE or NUKE_STATUS_ABORTED */
};

static struct nuke_dev *global_nuke; /* single-instance for miscdevice */

/* ================================================================
 *  file_operations: open / release
 * ================================================================ */

static int nuke_open(struct inode *inode, struct file *filp)
{
	struct nuke_dev *nuke = global_nuke;

	if (!nuke)
		return -ENODEV;

	filp->private_data = nuke;
	dev_info(&nuke->pdev->dev, "device opened\n");
	return 0;
}

static int nuke_release(struct inode *inode, struct file *filp)
{
	struct nuke_dev *nuke = filp->private_data;

	dev_info(&nuke->pdev->dev, "device closed\n");
	return 0;
}

/* ================================================================
 *  file_operations: write — load payload into DMA buffer
 * ================================================================ */

static ssize_t nuke_write(struct file *filp, const char __user *buf,
			  size_t count, loff_t *ppos)
{
	struct nuke_dev *nuke = filp->private_data;

	if (count > NUKE_DMA_BUF_SIZE) {
		dev_err(&nuke->pdev->dev,
			"payload too large: %zu > %d\n", count, NUKE_DMA_BUF_SIZE);
		return -EINVAL;
	}

	if (copy_from_user(nuke->dma_cpu, buf, count))
		return -EFAULT;

	nuke->payload_len = count;
	dev_info(&nuke->pdev->dev, "payload loaded: %zu bytes\n", count);

	return count;
}

/* ================================================================
 *  file_operations: read — block until launch complete, return result
 * ================================================================ */

static ssize_t nuke_read(struct file *filp, char __user *buf,
			 size_t count, loff_t *ppos)
{
	struct nuke_dev *nuke = filp->private_data;
	int ret;

	if (count < sizeof(u32))
		return -EINVAL;

	/* Wait for ISR to signal completion */
	ret = wait_event_interruptible(nuke->wq, nuke->complete);
	if (ret)
		return ret; /* signal interrupted */

	if (nuke->launch_status == NUKE_STATUS_ABORTED) {
		dev_info(&nuke->pdev->dev, "launch was ABORTED\n");
		nuke->complete = false;
		return 0; /* 0 bytes = aborted, no result */
	}

	if (copy_to_user(buf, &nuke->result, sizeof(u32)))
		return -EFAULT;

	dev_info(&nuke->pdev->dev, "result delivered: 0x%08x\n",
		 nuke->result);

	nuke->complete = false;
	return sizeof(u32);
}

/* ================================================================
 *  file_operations: ioctl — control the launch sequence
 * ================================================================ */

static long nuke_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct nuke_dev *nuke = filp->private_data;
	u32 status;

	switch (cmd) {
	case NUKE_ARM:
		if (nuke->payload_len == 0) {
			dev_err(&nuke->pdev->dev,
				"ARM failed: no payload loaded\n");
			return -EINVAL;
		}

		/* Set DMA address (guest physical) and length on the device */
		iowrite64((u64)nuke->dma_bus, nuke->mmio + NUKE_REG_DMA_ADDR);
		iowrite32(nuke->payload_len, nuke->mmio + NUKE_REG_DMA_LEN);

		/*
		 * Write ARM command with interrupt enable.
		 * The IEN bit in COMMAND is latched by the device
		 * and controls whether MSI fires on completion.
		 */
		iowrite32(NUKE_CMD_ARM | NUKE_CMD_IEN,
			  nuke->mmio + NUKE_REG_COMMAND);

		dev_info(&nuke->pdev->dev, "ARMED — payload at 0x%pad, %zu bytes\n",
			 &nuke->dma_bus, nuke->payload_len);
		break;

	case NUKE_LAUNCH:
		nuke->complete = false;
		iowrite32(NUKE_CMD_LAUNCH | NUKE_CMD_IEN,
			  nuke->mmio + NUKE_REG_COMMAND);
		dev_info(&nuke->pdev->dev, "LAUNCHED — countdown started\n");
		break;

	case NUKE_ABORT:
		iowrite32(NUKE_CMD_ABORT, nuke->mmio + NUKE_REG_COMMAND);
		dev_info(&nuke->pdev->dev, "ABORT sent\n");
		break;

	case NUKE_SET_COUNTDOWN:
		iowrite32((u32)arg, nuke->mmio + NUKE_REG_COUNTDOWN);
		dev_info(&nuke->pdev->dev, "countdown set to %lu\n", arg);
		break;

	case NUKE_GET_STATUS:
		status = ioread32(nuke->mmio + NUKE_REG_STATUS);
		if (copy_to_user((u32 __user *)arg, &status, sizeof(u32)))
			return -EFAULT;
		break;

	default:
		return -ENOTTY;
	}

	return 0;
}

/* ================================================================
 *  Interrupt handler
 * ================================================================ */

static irqreturn_t nuke_isr(int irq, void *dev_id)
{
	struct nuke_dev *nuke = dev_id;
	u32 irq_status;

	irq_status = ioread32(nuke->mmio + NUKE_REG_IRQ_STATUS);
	if (!irq_status)
		return IRQ_NONE;

	dev_info(&nuke->pdev->dev, "*** IRQ! irq_status=0x%08x ***\n",
		 irq_status);

	if (irq_status & NUKE_IRQ_COMPLETE) {
		/* Read damage assessment */
		nuke->result = ioread32(nuke->mmio + NUKE_REG_RESULT);
		nuke->launch_status = NUKE_STATUS_DONE;
		nuke->complete = true;
		wake_up_interruptible(&nuke->wq);

		dev_info(&nuke->pdev->dev,
			 "IMPACT CONFIRMED — damage assessment: 0x%08x\n",
			 nuke->result);
	}

	if (irq_status & NUKE_IRQ_ABORTED) {
		nuke->launch_status = NUKE_STATUS_ABORTED;
		nuke->complete = true;
		wake_up_interruptible(&nuke->wq);

		dev_info(&nuke->pdev->dev, "LAUNCH ABORTED\n");
	}

	/* ACK: clear all raised interrupts */
	iowrite32(irq_status, nuke->mmio + NUKE_REG_IRQ_ACK);

	return IRQ_HANDLED;
}

/* ================================================================
 *  file_operations table
 * ================================================================ */

static const struct file_operations nuke_fops = {
	.owner          = THIS_MODULE,
	.open           = nuke_open,
	.release        = nuke_release,
	.write          = nuke_write,
	.read           = nuke_read,
	.unlocked_ioctl = nuke_ioctl,
};

static struct miscdevice nuke_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name  = "nuke0",
	.fops  = &nuke_fops,
};

/* ================================================================
 *  PCI probe / remove
 * ================================================================ */

static int nuke_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct nuke_dev *nuke;
	int ret;
	u32 ident;

	nuke = devm_kzalloc(&pdev->dev, sizeof(*nuke), GFP_KERNEL);
	if (!nuke)
		return -ENOMEM;

	nuke->pdev = pdev;
	pci_set_drvdata(pdev, nuke);

	/* ---------- PCI enable ---------- */
	ret = pci_enable_device(pdev);
	if (ret) {
		dev_err(&pdev->dev, "pci_enable_device failed: %d\n", ret);
		return ret;
	}

	pci_set_master(pdev);

	/* ---------- DMA mask (device supports 28 bits) ---------- */
	ret = dma_set_mask(&pdev->dev, DMA_BIT_MASK(28));
	if (ret) {
		dev_err(&pdev->dev, "dma_set_mask failed: %d\n", ret);
		goto err_disable;
	}

	/* ---------- Request MMIO region (BAR0) ---------- */
	ret = pci_request_region(pdev, 0, "nuke");
	if (ret) {
		dev_err(&pdev->dev, "pci_request_region failed: %d\n", ret);
		goto err_disable;
	}

	nuke->mmio = pci_iomap(pdev, 0, 0);
	if (!nuke->mmio) {
		dev_err(&pdev->dev, "pci_iomap failed\n");
		ret = -ENOMEM;
		goto err_release_region;
	}

	/* ---------- Verify device ---------- */
	ident = ioread32(nuke->mmio + NUKE_REG_IDENT);
	if (ident != NUKE_IDENT) {
		dev_err(&pdev->dev, "unexpected IDENT: 0x%08x (expected 0x%08x)\n",
			ident, NUKE_IDENT);
		ret = -ENODEV;
		goto err_iounmap;
	}
	dev_info(&pdev->dev, "NUKE device identified (IDENT=0x%08x)\n", ident);

	/* ---------- Set up interrupts ---------- */
	ret = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_INTX);
	if (ret < 0) {
		dev_err(&pdev->dev, "pci_alloc_irq_vectors failed: %d\n", ret);
		goto err_iounmap;
	}
	nuke->irq = pci_irq_vector(pdev, 0);

	ret = request_irq(nuke->irq, nuke_isr, 0, "nuke", nuke);
	if (ret) {
		dev_err(&pdev->dev, "request_irq failed: %d\n", ret);
		goto err_free_vectors;
	}

	/* ---------- Allocate DMA buffer ---------- */
	nuke->dma_cpu = dma_alloc_coherent(&pdev->dev, NUKE_DMA_BUF_SIZE,
					   &nuke->dma_bus, GFP_KERNEL);
	if (!nuke->dma_cpu) {
		dev_err(&pdev->dev, "dma_alloc_coherent failed\n");
		ret = -ENOMEM;
		goto err_free_irq;
	}
	dev_info(&pdev->dev, "DMA buffer: cpu=%p bus=0x%pad\n",
		 nuke->dma_cpu, &nuke->dma_bus);

	/* ---------- Initialize wait queue ---------- */
	init_waitqueue_head(&nuke->wq);

	/* ---------- Register misc device ---------- */
	global_nuke = nuke;
	ret = misc_register(&nuke_misc);
	if (ret) {
		dev_err(&pdev->dev, "misc_register failed: %d\n", ret);
		goto err_dma_free;
	}

	dev_info(&pdev->dev, "NUKE device ready at /dev/nuke0\n");
	return 0;

err_dma_free:
	dma_free_coherent(&pdev->dev, NUKE_DMA_BUF_SIZE,
			  nuke->dma_cpu, nuke->dma_bus);
err_free_irq:
	free_irq(nuke->irq, nuke);
err_free_vectors:
	pci_free_irq_vectors(pdev);
err_iounmap:
	pci_iounmap(pdev, nuke->mmio);
err_release_region:
	pci_release_region(pdev, 0);
err_disable:
	pci_disable_device(pdev);
	return ret;
}

static void nuke_remove(struct pci_dev *pdev)
{
	struct nuke_dev *nuke = pci_get_drvdata(pdev);

	misc_deregister(&nuke_misc);
	global_nuke = NULL;

	dma_free_coherent(&pdev->dev, NUKE_DMA_BUF_SIZE,
			  nuke->dma_cpu, nuke->dma_bus);
	free_irq(nuke->irq, nuke);
	pci_free_irq_vectors(pdev);
	pci_iounmap(pdev, nuke->mmio);
	pci_release_region(pdev, 0);
	pci_disable_device(pdev);

	dev_info(&pdev->dev, "NUKE device removed\n");
}

/* ================================================================
 *  PCI ID table
 * ================================================================ */

static const struct pci_device_id nuke_pci_ids[] = {
	{ PCI_DEVICE(NUKE_VENDOR_ID, 0x11e9) },
	{ 0, }
};
MODULE_DEVICE_TABLE(pci, nuke_pci_ids);

static struct pci_driver nuke_driver = {
	.name     = "nuke",
	.id_table = nuke_pci_ids,
	.probe    = nuke_probe,
	.remove   = nuke_remove,
};
module_pci_driver(nuke_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Nuclear Launch Device Driver");
