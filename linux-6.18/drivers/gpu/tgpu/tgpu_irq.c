// SPDX-License-Identifier: GPL-2.0
#include "tgpu.h"
#include "tgpu_trace.h"

irqreturn_t tgpu_irq(int irq, void *opaque)
{
    struct tgpu_card *d = opaque;
    unsigned long flags;
    u32 pending;

    spin_lock_irqsave(&d->irq_lock, flags);
    if (d->irq_quiesced) {
        spin_unlock_irqrestore(&d->irq_lock, flags);
        return IRQ_HANDLED;
    }
    pending = rd(d, REG(IRQ_STATUS)) & rd(d, REG(IRQ_ENABLE));
    if (pending) {
        wr(d, REG(IRQ_ACK), pending);
        rd(d, REG(IRQ_STATUS));
    }
    spin_unlock_irqrestore(&d->irq_lock, flags);
    /* One vector may have acknowledged multiple sources. Only the command
     * waiter can attribute a completion to a ticket. */
    if (pending) {
        GPGPUTraceRecord rec = { .reset_generation = READ_ONCE(d->generation),
                                 .payload = pending };

        tgpu_trace_send(d, &rec, GPGPU_TRACE_IRQ_ENTRY, 0);
        trace_tgpu_job("irq", pci_dev_id(d->pci), READ_ONCE(d->generation),
                       0, 0, 0, 0, 0, pending);
        wake_up_all(&d->wait);
    }
    return IRQ_HANDLED;
}
