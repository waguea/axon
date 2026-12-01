#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "hw/pci/pci.h"
#include "hw/pci/msi.h"
#include "qom/object.h"

#define TYPE_AXON_PCI "axon-pci"
OBJECT_DECLARE_SIMPLE_TYPE(AxonState, AXON_PCI)

#define AXON_VENDOR_ID 0x1AAD
#define AXON_DEVICE_ID 0xA001
#define AXON_SUBSYSTEM_ID 0x0001
#define AXON_REVISION  0x01
#define AXON_CLASS_CODE 0x1200

#define AXON_MMIO_SIZE 0x1000

#define REG_ID          0x000
#define REG_VERSION     0x004
#define REG_CAP         0x008
#define REG_STATUS      0x00C
#define REG_IRQ_STATUS  0x010
#define REG_IRQ_MASK    0x014
#define REG_CMD_OPCODE  0x018
#define REG_CMD_CTRL    0x01C
#define REG_SRC_A_LO    0x020
#define REG_SRC_A_HI    0x024
#define REG_SRC_B_LO    0x028
#define REG_SRC_B_HI    0x02C
#define REG_DST_LO      0x030
#define REG_DST_HI      0x034
#define REG_LEN         0x038
#define REG_DIMS        0x03C
#define REG_COMPLETION  0x040
#define REG_ERR_DETAIL  0x044

#define REG_SQ_BASE_LO  0x080
#define REG_SQ_BASE_HI  0x084
#define REG_SQ_SIZE     0x088
#define REG_SQ_TAIL     0x08C
#define REG_CQ_BASE_LO  0x090
#define REG_CQ_BASE_HI  0x094
#define REG_CQ_SIZE     0x098
#define REG_CQ_HEAD     0x09C
#define REG_QUEUE_CTRL  0x0A0
#define REG_CQ_TAIL     0x0A4

#define AXON_MAGIC   0x41584F4E /* "AXON" */
#define AXON_VERSION 0x00000400 /* v0.4.0 adds async submission/CQ tail */

#define AXON_CAP_COPY      (1u << 0)
#define AXON_CAP_VADD      (1u << 1)
#define AXON_CAP_DOT       (1u << 2)
#define AXON_CAP_MATMUL    (1u << 3)
#define AXON_CAP_ASYNC     (1u << 4)
#define AXON_CAP_MSI       (1u << 8)
#define AXON_CAP_DMA64     (1u << 16)

#define AXON_STATUS_BUSY   (1u << 0)
#define AXON_STATUS_DONE   (1u << 1)
#define AXON_STATUS_ERR    (1u << 2)
#define AXON_STATUS_ERR_CODE_SHIFT 8
#define AXON_STATUS_ERR_CODE_MASK  0xff00u

#define AXON_CMD_START       (1u << 0)
#define AXON_CMD_ABORT       (1u << 1)
#define AXON_CMD_IRQ_ON_DONE (1u << 2)

#define AXON_IRQ_DONE (1u << 0)
#define AXON_IRQ_ERR  (1u << 1)

#define AXON_OP_COPY   0u
#define AXON_OP_VADD   1u
#define AXON_OP_DOT    2u
#define AXON_OP_MATMUL 3u

#define AXON_MAX_LEN      4096u
#define AXON_ERR_BAD_LEN  1u
#define AXON_ERR_BAD_OP   2u
#define AXON_ERR_BAD_DIMS 3u

typedef struct AxonSQE {
    uint32_t opcode;
    uint32_t flags;
    uint32_t len;
    uint32_t dims;
    uint32_t tag;
    uint32_t reserved;
    uint64_t src_a;
    uint64_t src_b;
    uint64_t dst;
} AxonSQE;

typedef struct AxonCQE {
    uint32_t tag;
    uint32_t status;
    uint32_t completion;
    uint32_t err_detail;
} AxonCQE;

struct AxonState {
    PCIDevice pdev;
    MemoryRegion mmio;

    uint32_t status;
    uint32_t irq_status;
    uint32_t irq_mask;
    uint32_t cmd_opcode;
    uint32_t cmd_ctrl;
    uint32_t src_a_lo;
    uint32_t src_a_hi;
    uint32_t src_b_lo;
    uint32_t src_b_hi;
    uint32_t dst_lo;
    uint32_t dst_hi;
    uint32_t len;
    uint32_t dims;
    uint32_t completion;
    uint32_t err_detail;

    uint32_t sq_base_lo, sq_base_hi, sq_size, sq_tail, sq_head;
    uint32_t cq_base_lo, cq_base_hi, cq_size, cq_head, cq_tail;
    uint32_t queue_ctrl;
};

static uint64_t axon_make_addr(uint32_t lo, uint32_t hi)
{
    return ((uint64_t)hi << 32) | lo;
}

static void axon_raise_irq(AxonState *s, uint32_t bits)
{
    s->irq_status |= bits;
    if (s->irq_status & s->irq_mask) {
        if (msi_enabled(&s->pdev)) {
            msi_notify(&s->pdev, 0);
        } else {
            pci_set_irq(&s->pdev, 1);
        }
    }
}

static void axon_set_status(AxonState *s, bool ok, uint32_t err_detail)
{
    s->status &= ~(AXON_STATUS_BUSY | AXON_STATUS_DONE |
                   AXON_STATUS_ERR | AXON_STATUS_ERR_CODE_MASK);
    s->status |= AXON_STATUS_DONE;
    if (ok) {
        s->err_detail = 0;
    } else {
        s->status |= AXON_STATUS_ERR |
                     ((err_detail & 0xffu) << AXON_STATUS_ERR_CODE_SHIFT);
        s->err_detail = err_detail;
    }
}

static void axon_cmd_finish(AxonState *s, bool ok, uint32_t err_detail)
{
    axon_set_status(s, ok, err_detail);
    if (s->cmd_ctrl & AXON_CMD_IRQ_ON_DONE)
        axon_raise_irq(s, ok ? AXON_IRQ_DONE : AXON_IRQ_ERR);
    s->completion++;
    s->cmd_ctrl &= ~AXON_CMD_START;
}

static void axon_abort(AxonState *s)
{
    s->status &= ~(AXON_STATUS_BUSY | AXON_STATUS_DONE |
                   AXON_STATUS_ERR | AXON_STATUS_ERR_CODE_MASK);
    s->err_detail = 0;
    s->irq_status = 0;
    s->cmd_ctrl &= ~(AXON_CMD_START | AXON_CMD_ABORT);
    if (!msi_enabled(&s->pdev))
        pci_set_irq(&s->pdev, 0);
}

static int axon_decode_dims(uint32_t dims, uint32_t *m, uint32_t *k, uint32_t *n)
{
    *m = dims & 0x3ffu;
    *k = (dims >> 10) & 0x3ffu;
    *n = (dims >> 20) & 0x3ffu;
    if (!*m || !*k || !*n)
        return AXON_ERR_BAD_DIMS;
    return 0;
}

static uint32_t axon_execute(AxonState *s, uint32_t opcode, uint64_t src_a,
                             uint64_t src_b, uint64_t dst, uint32_t len,
                             uint32_t dims)
{
    g_autofree int32_t *a = NULL;
    g_autofree int32_t *b = NULL;
    g_autofree int32_t *out = NULL;
    size_t a_bytes = 0, b_bytes = 0, out_bytes = 0;
    uint32_t m = 0, k = 0, n = 0, i, row, col, idx;
    int64_t acc;
    uint32_t err;

    switch (opcode) {
    case AXON_OP_COPY:
        if (!len || len > AXON_MAX_LEN)
            return AXON_ERR_BAD_LEN;
        a_bytes = out_bytes = (size_t)len * sizeof(int32_t);
        break;
    case AXON_OP_VADD:
    case AXON_OP_DOT:
        if (!len || len > AXON_MAX_LEN)
            return AXON_ERR_BAD_LEN;
        a_bytes = b_bytes = (size_t)len * sizeof(int32_t);
        out_bytes = (opcode == AXON_OP_DOT) ? sizeof(int32_t) : a_bytes;
        break;
    case AXON_OP_MATMUL:
        err = axon_decode_dims(dims, &m, &k, &n);
        if (err)
            return err;
        if ((uint64_t)m * k > AXON_MAX_LEN ||
            (uint64_t)k * n > AXON_MAX_LEN ||
            (uint64_t)m * n > AXON_MAX_LEN)
            return AXON_ERR_BAD_LEN;
        a_bytes = (size_t)m * k * sizeof(int32_t);
        b_bytes = (size_t)k * n * sizeof(int32_t);
        out_bytes = (size_t)m * n * sizeof(int32_t);
        break;
    default:
        return AXON_ERR_BAD_OP;
    }

    if (a_bytes) {
        a = g_new0(int32_t, a_bytes / sizeof(int32_t));
        pci_dma_read(&s->pdev, src_a, a, a_bytes);
    }
    if (b_bytes) {
        b = g_new0(int32_t, b_bytes / sizeof(int32_t));
        pci_dma_read(&s->pdev, src_b, b, b_bytes);
    }
    out = g_new0(int32_t, out_bytes / sizeof(int32_t));

    switch (opcode) {
    case AXON_OP_COPY:
        for (i = 0; i < len; i++)
            out[i] = a[i];
        break;
    case AXON_OP_VADD:
        for (i = 0; i < len; i++)
            out[i] = a[i] + b[i];
        break;
    case AXON_OP_DOT:
        acc = 0;
        for (i = 0; i < len; i++)
            acc += (int64_t)a[i] * b[i];
        out[0] = (int32_t)acc;
        break;
    case AXON_OP_MATMUL:
        for (row = 0; row < m; row++) {
            for (col = 0; col < n; col++) {
                acc = 0;
                for (idx = 0; idx < k; idx++)
                    acc += (int64_t)a[row * k + idx] * b[idx * n + col];
                out[row * n + col] = (int32_t)acc;
            }
        }
        break;
    }

    pci_dma_write(&s->pdev, dst, out, out_bytes);
    return 0;
}

static void axon_ring_push_cqe(AxonState *s, uint32_t tag, uint32_t ok, uint32_t err_detail)
{
    AxonCQE cqe = {0};
    uint64_t base;
    uint32_t slot;

    if (!s->cq_size)
        return;
    base = axon_make_addr(s->cq_base_lo, s->cq_base_hi);
    slot = s->cq_tail % s->cq_size;
    cqe.tag = tag;
    cqe.status = ok ? 0 : 1;
    cqe.completion = s->completion;
    cqe.err_detail = err_detail;
    pci_dma_write(&s->pdev, base + (uint64_t)slot * sizeof(cqe), &cqe, sizeof(cqe));
    s->cq_tail = (s->cq_tail + 1) % s->cq_size;
}

static void axon_process_ring(AxonState *s)
{
    uint64_t sq_base;
    if (!(s->queue_ctrl & 1u) || !s->sq_size || !s->cq_size)
        return;
    sq_base = axon_make_addr(s->sq_base_lo, s->sq_base_hi);
    while (s->sq_head != s->sq_tail) {
        AxonSQE sqe = {0};
        uint32_t slot = s->sq_head % s->sq_size;
        uint32_t err;
        bool ok;
        pci_dma_read(&s->pdev, sq_base + (uint64_t)slot * sizeof(sqe), &sqe, sizeof(sqe));
        s->sq_head = (s->sq_head + 1) % s->sq_size;
        err = axon_execute(s, sqe.opcode, sqe.src_a, sqe.src_b, sqe.dst,
                           sqe.len, sqe.dims);
        ok = (err == 0);
        axon_set_status(s, ok, err);
        s->completion++;
        axon_ring_push_cqe(s, sqe.tag, ok, err);
        if (s->cmd_ctrl & AXON_CMD_IRQ_ON_DONE)
            axon_raise_irq(s, ok ? AXON_IRQ_DONE : AXON_IRQ_ERR);
    }
}

static void axon_start_cmd(AxonState *s)
{
    uint64_t src_a = axon_make_addr(s->src_a_lo, s->src_a_hi);
    uint64_t src_b = axon_make_addr(s->src_b_lo, s->src_b_hi);
    uint64_t dst = axon_make_addr(s->dst_lo, s->dst_hi);
    uint32_t err;

    if (s->status & AXON_STATUS_BUSY) {
        return;
    }

    s->status = AXON_STATUS_BUSY;
    s->status &= ~(AXON_STATUS_DONE | AXON_STATUS_ERR);

    err = axon_execute(s, s->cmd_opcode, src_a, src_b, dst, s->len, s->dims);
    axon_cmd_finish(s, err == 0, err);
}

static uint64_t axon_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    AxonState *s = opaque;
    uint64_t val = 0;

    if (size != 4) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "axon: invalid read size %u at 0x%" HWADDR_PRIx "\n",
                      size, addr);
        return ~0ULL;
    }

    switch (addr) {
    case REG_ID:
        val = AXON_MAGIC;
        break;
    case REG_VERSION:
        val = AXON_VERSION;
        break;
    case REG_CAP:
        val = AXON_CAP_COPY | AXON_CAP_VADD | AXON_CAP_DOT | AXON_CAP_MATMUL |
              AXON_CAP_ASYNC | AXON_CAP_MSI | AXON_CAP_DMA64;
        break;
    case REG_STATUS:
        val = s->status;
        break;
    case REG_IRQ_STATUS:
        val = s->irq_status;
        break;
    case REG_IRQ_MASK:
        val = s->irq_mask;
        break;
    case REG_CMD_OPCODE:
        val = s->cmd_opcode;
        break;
    case REG_CMD_CTRL:
        val = s->cmd_ctrl;
        break;
    case REG_SRC_A_LO:
        val = s->src_a_lo;
        break;
    case REG_SRC_A_HI:
        val = s->src_a_hi;
        break;
    case REG_SRC_B_LO:
        val = s->src_b_lo;
        break;
    case REG_SRC_B_HI:
        val = s->src_b_hi;
        break;
    case REG_DST_LO:
        val = s->dst_lo;
        break;
    case REG_DST_HI:
        val = s->dst_hi;
        break;
    case REG_LEN:
        val = s->len;
        break;
    case REG_DIMS:
        val = s->dims;
        break;
    case REG_COMPLETION:
        val = s->completion;
        break;
    case REG_ERR_DETAIL:
        val = s->err_detail;
        break;
    case REG_SQ_BASE_LO: val = s->sq_base_lo; break;
    case REG_SQ_BASE_HI: val = s->sq_base_hi; break;
    case REG_SQ_SIZE: val = s->sq_size; break;
    case REG_SQ_TAIL: val = s->sq_tail; break;
    case REG_CQ_BASE_LO: val = s->cq_base_lo; break;
    case REG_CQ_BASE_HI: val = s->cq_base_hi; break;
    case REG_CQ_SIZE: val = s->cq_size; break;
    case REG_CQ_HEAD: val = s->cq_head; break;
    case REG_QUEUE_CTRL: val = s->queue_ctrl; break;
    case REG_CQ_TAIL: val = s->cq_tail; break;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "axon: unimplemented read at 0x%" HWADDR_PRIx "\n", addr);
        val = 0;
        break;
    }

    return val;
}

static void axon_mmio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    AxonState *s = opaque;

    if (size != 4) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "axon: invalid write size %u at 0x%" HWADDR_PRIx "\n",
                      size, addr);
        return;
    }

    switch (addr) {
    case REG_IRQ_STATUS:
        s->irq_status &= ~(uint32_t)val; /* RW1C */
        if (!s->irq_status && !msi_enabled(&s->pdev)) {
            pci_set_irq(&s->pdev, 0);
        }
        break;
    case REG_IRQ_MASK:
        s->irq_mask = (uint32_t)val;
        break;
    case REG_CMD_OPCODE:
        s->cmd_opcode = (uint32_t)val;
        break;
    case REG_CMD_CTRL: {
        uint32_t ctrl = (uint32_t)val;
        if (ctrl & AXON_CMD_ABORT) {
            axon_abort(s);
            ctrl &= ~AXON_CMD_ABORT;
        }
        s->cmd_ctrl = ctrl;
        if (ctrl & AXON_CMD_START) {
            axon_start_cmd(s);
        }
        break;
    }
    case REG_SRC_A_LO:
        s->src_a_lo = (uint32_t)val;
        break;
    case REG_SRC_A_HI:
        s->src_a_hi = (uint32_t)val;
        break;
    case REG_SRC_B_LO:
        s->src_b_lo = (uint32_t)val;
        break;
    case REG_SRC_B_HI:
        s->src_b_hi = (uint32_t)val;
        break;
    case REG_DST_LO:
        s->dst_lo = (uint32_t)val;
        break;
    case REG_DST_HI:
        s->dst_hi = (uint32_t)val;
        break;
    case REG_LEN:
        s->len = (uint32_t)val;
        break;
    case REG_DIMS:
        s->dims = (uint32_t)val;
        break;
    case REG_SQ_BASE_LO: s->sq_base_lo = val; break;
    case REG_SQ_BASE_HI: s->sq_base_hi = val; break;
    case REG_SQ_SIZE: s->sq_size = val; break;
    case REG_SQ_TAIL: s->sq_tail = val; if (s->queue_ctrl & 1u) axon_process_ring(s); break;
    case REG_CQ_BASE_LO: s->cq_base_lo = val; break;
    case REG_CQ_BASE_HI: s->cq_base_hi = val; break;
    case REG_CQ_SIZE: s->cq_size = val; break;
    case REG_CQ_HEAD: s->cq_head = val; break;
    case REG_QUEUE_CTRL:
        s->queue_ctrl = val;
        if (val & 2u) {
            s->sq_head = s->sq_tail = s->cq_head = s->cq_tail = 0;
            s->irq_status = 0;
            if (!msi_enabled(&s->pdev))
                pci_set_irq(&s->pdev, 0);
            s->queue_ctrl &= ~2u;
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "axon: unimplemented write at 0x%" HWADDR_PRIx " val=0x%" PRIx64 "\n",
                      addr, val);
        break;
    }
}

static const MemoryRegionOps axon_mmio_ops = {
    .read = axon_mmio_read,
    .write = axon_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void axon_pci_realize(PCIDevice *pdev, Error **errp)
{
    AxonState *s = AXON_PCI(pdev);

    pdev->config[PCI_INTERRUPT_PIN] = 1;
    pci_set_word(pdev->config + PCI_SUBSYSTEM_VENDOR_ID, AXON_VENDOR_ID);
    pci_set_word(pdev->config + PCI_SUBSYSTEM_ID, AXON_SUBSYSTEM_ID);

    if (msi_init(pdev, 0, 1, true, false, errp)) {
        return;
    }

    memory_region_init_io(&s->mmio, OBJECT(s), &axon_mmio_ops, s,
                          "axon-mmio", AXON_MMIO_SIZE);
    pci_register_bar(pdev, 0,
                     PCI_BASE_ADDRESS_SPACE_MEMORY | PCI_BASE_ADDRESS_MEM_TYPE_64,
                     &s->mmio);
}

static void axon_pci_exit(PCIDevice *pdev)
{
    msi_uninit(pdev);
}

static void axon_pci_reset(DeviceState *dev)
{
    AxonState *s = AXON_PCI(dev);
    s->status = 0;
    s->irq_status = 0;
    s->irq_mask = 0;
    s->cmd_opcode = 0;
    s->cmd_ctrl = 0;
    s->src_a_lo = 0;
    s->src_a_hi = 0;
    s->src_b_lo = 0;
    s->src_b_hi = 0;
    s->dst_lo = 0;
    s->dst_hi = 0;
    s->len = 0;
    s->dims = 0;
    s->completion = 0;
    s->err_detail = 0;
    s->sq_base_lo = s->sq_base_hi = s->sq_size = s->sq_tail = s->sq_head = 0;
    s->cq_base_lo = s->cq_base_hi = s->cq_size = s->cq_head = s->cq_tail = 0;
    s->queue_ctrl = 0;
}

static void axon_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = axon_pci_realize;
    k->exit = axon_pci_exit;
    k->vendor_id = AXON_VENDOR_ID;
    k->device_id = AXON_DEVICE_ID;
    k->revision = AXON_REVISION;
    k->class_id = AXON_CLASS_CODE;
    dc->desc = "AXON educational accelerator";
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    device_class_set_legacy_reset(dc, axon_pci_reset);
}

static const TypeInfo axon_pci_info = {
    .name = TYPE_AXON_PCI,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(AxonState),
    .class_init = axon_class_init,
    .interfaces = (InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void axon_pci_register_types(void)
{
    type_register_static(&axon_pci_info);
}

type_init(axon_pci_register_types)
