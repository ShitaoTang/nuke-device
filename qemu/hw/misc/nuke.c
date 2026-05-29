/*
 * QEMU Nuclear Launch Device
 *
 * A PCI device that simulates a nuclear missile launch console.
 * Demonstrates MMIO, DMA, MSI interrupts, and hardware state machines.
 *
 * Copyright (c) 2026
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/pci/pci.h"
#include "hw/pci/msi.h"
#include "qom/object.h"
#include "qemu/module.h"

#define TYPE_PCI_NUKE_DEVICE "nuke"
typedef struct NukeState NukeState;
DECLARE_INSTANCE_CHECKER(NukeState, NUKE, TYPE_PCI_NUKE_DEVICE)

/* --- Device identification --- */
#define NUKE_IDENT          0x4E554B45  /* "NUKE" */

/* --- Status register bits (0x04, RO) --- */
#define NUKE_STATUS_ARMED    (1 << 0)
#define NUKE_STATUS_COUNTING (1 << 1)
#define NUKE_STATUS_DONE     (1 << 2)
#define NUKE_STATUS_ABORTED  (1 << 3)

/* --- Command register bits (0x08, WO/trigger) --- */
#define NUKE_CMD_ARM         (1 << 0)
#define NUKE_CMD_LAUNCH      (1 << 1)
#define NUKE_CMD_ABORT       (1 << 2)
#define NUKE_CMD_IEN         (1 << 3)  /* interrupt enable */

/* --- IRQ status register bits (0x0C, RO) --- */
#define NUKE_IRQ_COMPLETE    (1 << 0)
#define NUKE_IRQ_ABORTED     (1 << 1)

/* --- Internal constants --- */
#define DMA_BUF_SIZE         4096

struct NukeState {
    PCIDevice pdev;
    MemoryRegion mmio;

    /* --- Device registers --- */
    uint32_t status;        /* bitmask: ARMED|COUNTING|DONE|ABORTED */
    uint32_t irq_status;    /* bitmask: COMPLETE|ABORTED */
    uint32_t result;        /* XOR checksum of DMA payload */
    uint32_t countdown_seed;/* initial countdown value */
    uint32_t countdown;     /* current countdown tick */
    bool ien;               /* interrupt enable (separate from status!) */

    /* --- DMA --- */
    dma_addr_t dma_addr;
    uint32_t dma_len;
    uint8_t dma_buf[DMA_BUF_SIZE];

    /* --- Timer --- */
    QEMUTimer timer;
};

/* ================================================================
 *  Interrupt helpers
 * ================================================================ */

static bool nuke_msi_enabled(NukeState *s)
{
    return msi_enabled(&s->pdev);
}

static void nuke_raise_irq(NukeState *s, uint32_t val)
{
    s->irq_status |= val;
    if (s->irq_status) {
        if (nuke_msi_enabled(s)) {
            msi_notify(&s->pdev, 0);
        } else {
            pci_set_irq(&s->pdev, 1);
        }
    }
}

static void nuke_lower_irq(NukeState *s, uint32_t val)
{
    s->irq_status &= ~val;
    if (!s->irq_status && !nuke_msi_enabled(s)) {
        pci_set_irq(&s->pdev, 0);
    }
}

/* ================================================================
 *  Timer callback: countdown tick
 * ================================================================ */

static void nuke_countdown_tick(void *opaque)
{
    NukeState *s = NUKE(opaque);

    s->countdown--;
    if (s->countdown > 0) {
        /* keep ticking every simulated second */
        timer_mod(&s->timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1000);
        return;
    }

    /* ---- LAUNCH COMPLETE ---- */
    s->status &= ~NUKE_STATUS_COUNTING;
    s->status |= NUKE_STATUS_DONE;

    if (s->ien) {
        nuke_raise_irq(s, NUKE_IRQ_COMPLETE);
    }
}

/* ================================================================
 *  MMIO read / write
 * ================================================================ */

static uint64_t nuke_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    NukeState *s = NUKE(opaque);
    uint64_t val = ~0ULL;

    switch (addr) {
    case 0x00: /* IDENT */
        val = NUKE_IDENT;
        break;
    case 0x04: /* STATUS */
        val = s->status;
        break;
    case 0x08: /* COMMAND (read returns 0) */
        val = 0;
        break;
    case 0x0C: /* IRQ_STATUS */
        val = s->irq_status;
        break;
    case 0x1C: /* RESULT */
        val = s->result;
        break;
    case 0x20: /* COUNTDOWN (reads current value) */
        val = s->countdown;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "NUKE: unknown MMIO read at 0x%02" HWADDR_PRIx "\n",
                      addr);
        break;
    }

    return val;
}

static void nuke_mmio_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    NukeState *s = NUKE(opaque);

    switch (addr) {
    case 0x08: /* COMMAND */
        /* --- ABORT (valid from ARMED or COUNTING) --- */
        if (val & NUKE_CMD_ABORT) {
            if (s->status & NUKE_STATUS_COUNTING) {
                timer_del(&s->timer);
                s->status &= ~NUKE_STATUS_COUNTING;
                s->status |= NUKE_STATUS_ABORTED;
                if (val & NUKE_CMD_IEN) {
                    nuke_raise_irq(s, NUKE_IRQ_ABORTED);
                }
            } else if (s->status & NUKE_STATUS_ARMED) {
                s->status &= ~NUKE_STATUS_ARMED;
                /* back to IDLE, no IRQ */
            }
            break;
        }

        /* --- LAUNCH (valid only from ARMED) --- */
        if (val & NUKE_CMD_LAUNCH) {
            if (!(s->status & NUKE_STATUS_ARMED)) {
                qemu_log_mask(LOG_GUEST_ERROR,
                    "NUKE: LAUNCH with no ARMED status\n");
                break;
            }
            if (s->dma_len == 0 || s->dma_len > DMA_BUF_SIZE) {
                qemu_log_mask(LOG_GUEST_ERROR,
                    "NUKE: LAUNCH with invalid dma_len=%u\n", s->dma_len);
                break;
            }

            /* DMA: read payload from guest memory */
            pci_dma_read(&s->pdev, s->dma_addr, s->dma_buf, s->dma_len);

            /* Compute XOR checksum of payload ("damage assessment") */
            {
                uint32_t xsum = 0;
                uint32_t i;
                for (i = 0; i < s->dma_len; i++) {
                    xsum ^= (uint32_t)s->dma_buf[i] << ((i & 3) * 8);
                    if ((i & 3) == 3 || i == s->dma_len - 1) {
                        s->result ^= xsum;
                        xsum = 0;
                    }
                }
            }

            /* Transition to COUNTING, start countdown */
            s->status &= ~NUKE_STATUS_ARMED;
            s->status |= NUKE_STATUS_COUNTING;
            s->countdown = s->countdown_seed;
            timer_mod(&s->timer,
                      qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1000);
            break;
        }

        /* --- ARM (valid only from IDLE) --- */
        if (val & NUKE_CMD_ARM) {
            if (s->status != 0) {
                qemu_log_mask(LOG_GUEST_ERROR,
                    "NUKE: ARM requires IDLE state (current=0x%x)\n",
                    s->status);
                break;
            }
            if (s->dma_addr == 0) {
                qemu_log_mask(LOG_GUEST_ERROR,
                    "NUKE: ARM requires DMA_ADDR to be set\n");
                break;
            }
            s->status |= NUKE_STATUS_ARMED;
            s->result = 0;  /* clear previous result */
        }

        /* Any write to COMMAND updates IEN */
        s->ien = !!(val & NUKE_CMD_IEN);
        break;

    case 0x10: /* DMA_ADDR */
        if (!(s->status & NUKE_STATUS_COUNTING)) {
            if (size == 8) {
                s->dma_addr = val;
            } else {
                s->dma_addr = (s->dma_addr & ~0xFFFFFFFFULL)
                              | (val & 0xFFFFFFFFULL);
            }
        }
        break;

    case 0x14: /* DMA_ADDR high 32 bits (4-byte access only) */
        if (!(s->status & NUKE_STATUS_COUNTING)) {
            s->dma_addr = (s->dma_addr & 0xFFFFFFFFULL) |
                          ((uint64_t)(val & 0xFFFFFFFFULL) << 32);
        }
        break;

    case 0x18: /* DMA_LEN */
        if (!(s->status & NUKE_STATUS_COUNTING)) {
            s->dma_len = val & 0xFFF; /* max 4096 */
        }
        break;

    case 0x20: /* COUNTDOWN seed */
        if (!(s->status & NUKE_STATUS_COUNTING)) {
            s->countdown_seed = val;
        }
        break;

    case 0x60: /* IRQ_RAISE: manual trigger for testing */
        nuke_raise_irq(s, val);
        break;

    case 0x64: /* IRQ_ACK: clear interrupt */
        nuke_lower_irq(s, val);
        break;

    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "NUKE: unknown MMIO write at 0x%02" HWADDR_PRIx
                      " val=0x%" PRIx64 "\n", addr, val);
        break;
    }
}

static const MemoryRegionOps nuke_mmio_ops = {
    .read = nuke_mmio_read,
    .write = nuke_mmio_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
};

/* ================================================================
 *  PCI realize / exit
 * ================================================================ */

static void nuke_realize(PCIDevice *pdev, Error **errp)
{
    NukeState *s = NUKE(pdev);
    uint8_t *pci_conf = pdev->config;

    pci_config_set_interrupt_pin(pci_conf, 1);

    if (msi_init(pdev, 0, 1, true, false, errp)) {
        return;
    }

    timer_init_ms(&s->timer, QEMU_CLOCK_VIRTUAL, nuke_countdown_tick, s);

    /* Default countdown: 5 seconds */
    s->countdown_seed = 5;

    memory_region_init_io(&s->mmio, OBJECT(s), &nuke_mmio_ops, s,
                          "nuke-mmio", 4 * 1024);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmio);
}

static void nuke_exit(PCIDevice *pdev)
{
    NukeState *s = NUKE(pdev);

    timer_del(&s->timer);
    msi_uninit(pdev);
}

/* ================================================================
 *  QOM type registration
 * ================================================================ */

static void nuke_class_init(ObjectClass *class, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(class);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(class);

    k->realize = nuke_realize;
    k->exit = nuke_exit;
    k->vendor_id = PCI_VENDOR_ID_QEMU;
    k->device_id = 0x11e9;
    k->revision = 0x01;
    k->class_id = PCI_CLASS_OTHERS;
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static void nuke_register_types(void)
{
    static InterfaceInfo interfaces[] = {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    };
    static const TypeInfo nuke_info = {
        .name          = TYPE_PCI_NUKE_DEVICE,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(NukeState),
        .class_init    = nuke_class_init,
        .interfaces    = interfaces,
    };

    type_register_static(&nuke_info);
}
type_init(nuke_register_types)
