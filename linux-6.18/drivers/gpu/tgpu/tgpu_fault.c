// SPDX-License-Identifier: GPL-2.0
#include "tgpu.h"

static pci_ers_result_t tgpu_error(struct pci_dev *pci, pci_channel_state_t state)
{
    struct tgpu_card *d = pci_get_drvdata(pci);

    mutex_lock(&d->lock);
    d->offline = true;
    mutex_unlock(&d->lock);
    if (state == pci_channel_io_perm_failure)
        return PCI_ERS_RESULT_DISCONNECT;
    return state == pci_channel_io_frozen ? PCI_ERS_RESULT_NEED_RESET :
                                            PCI_ERS_RESULT_CAN_RECOVER;
}

static pci_ers_result_t tgpu_mmio(struct pci_dev *pci)
{
    struct tgpu_card *d = pci_get_drvdata(pci);

    return rd(d, REG(DEV_ID)) == GPGPU_DEV_ID_VALUE ?
        PCI_ERS_RESULT_RECOVERED : PCI_ERS_RESULT_NEED_RESET;
}

static pci_ers_result_t tgpu_slot_reset(struct pci_dev *pci)
{
    struct tgpu_card *d = pci_get_drvdata(pci);
    pci_ers_result_t result = PCI_ERS_RESULT_DISCONNECT;

    /* Serialize recovery with the final pci_clear_master() in shutdown. */
    mutex_lock(&d->lock);
    if (!READ_ONCE(d->stopping) && !pci_enable_device_mem(pci)) {
        pci_restore_state(pci);
        pci_set_master(pci);
        result = PCI_ERS_RESULT_RECOVERED;
    }
    mutex_unlock(&d->lock);
    return result;
}

static void tgpu_resume(struct pci_dev *pci)
{
    struct tgpu_card *d = pci_get_drvdata(pci);

    mutex_lock(&d->lock);
    if (!READ_ONCE(d->stopping)) {
        tgpu_init_hw(d);
        d->offline = false;
    }
    mutex_unlock(&d->lock);
}

static void tgpu_reset_prepare(struct pci_dev *pci)
{
    tgpu_error(pci, pci_channel_io_frozen);
}

const struct pci_error_handlers tgpu_aer = {
    .error_detected = tgpu_error,
    .mmio_enabled = tgpu_mmio,
    .slot_reset = tgpu_slot_reset,
    .resume = tgpu_resume,
    .reset_prepare = tgpu_reset_prepare,
    .reset_done = tgpu_resume,
};

#include "tgpu_trace.h"

/* Fault service cannot queue a copy behind the suspended dispatch. The
 * device completes this BAR0 DMA synchronously, before the status read. */
static int migrate(struct tgpu_ctx *c, struct tgpu_bo *bo, u32 i, bool to_cpu)
{
    struct tgpu_card *d = c->card;
    u64 io = bo->dma + (u64)i * PAGE64;
    u64 phys = bo->phys + (u64)i * PAGE64;

    if (to_cpu) {
        tgpu_pte(c, bo->va + i * PAGE64, 0);
        tgpu_flush(c);
    }
    wr_pair(d, REG(DMA_SRC_LO), to_cpu ? phys : io);
    wr_pair(d, REG(DMA_DST_LO), to_cpu ? io : phys);
    wr(d, REG(DMA_SIZE), PAGE64);
    dma_wmb();
    wr(d, REG(DMA_CTRL), GPGPU_DMA_START |
       (to_cpu ? GPGPU_DMA_DIR_FROM_VRAM : GPGPU_DMA_DIR_TO_VRAM));
    if (rd(d, REG(DMA_STATUS)) != GPGPU_DMA_COMPLETE)
        return -EIO;
    dma_rmb();
    if (to_cpu)
        clear_bit(i, bo->resident);
    else
        set_bit(i, bo->resident);
    tgpu_map_page(c, bo, i);
    tgpu_flush(c);
    return 0;
}

int tgpu_restore(struct tgpu_ctx *c, struct tgpu_bo *bo, u64 offset, u64 size)
{
    u32 i;

    for (i = offset / PAGE64; i <= (offset + size - 1) / PAGE64; i++) {
        if (test_bit(i, bo->resident) && migrate(c, bo, i, true)) {
            tgpu_init_hw(c->card);
            return -EIO;
        }
    }
    return 0;
}

int tgpu_fault(struct tgpu_ctx *c, u64 seq)
{
    struct tgpu_card *d = c->card;
    u64 token = rd_pair(d, REG(MANAGED_FAULT_TOKEN_LO));
    u32 va = rd(d, REG(MANAGED_FAULT_VA));
    u32 access = rd(d, REG(MANAGED_FAULT_ACCESS));
    struct tgpu_bo *bo;
    unsigned long idx;
    int ret = -EFAULT;

    if (!token || rd(d, REG(MANAGED_FAULT_CONTEXT)) != c->id ||
        rd(d, REG(MANAGED_FAULT_RESET_GENERATION)) != c->generation)
        return -ESTALE;
    xa_for_each(&c->objects, idx, bo) {
        u32 i;

        if (!bo->backing || va < bo->va || (u64)va - bo->va >= bo->size ||
            !access || (access & ~bo->permissions))
            continue;
        i = (va - bo->va) / PAGE64;
        if (!test_bit(i, bo->resident))
            ret = migrate(c, bo, i, false);
        break;
    }
    trace_tgpu_job("page_fault", pci_dev_id(d->pci), c->generation, c->id,
                   0, 0, GPGPU_ENGINE_COMPUTE, seq, ret);
    wr_pair(d, REG(MANAGED_ACTION_TOKEN_LO), token);
    wr(d, REG(MANAGED_FAULT_ACTION), ret ? GPGPU_MANAGED_ACTION_ABORT :
                                           GPGPU_MANAGED_ACTION_RESUME);
    return ret;
}
