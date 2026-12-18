// SPDX-License-Identifier: GPL-2.0
#include "tgpu.h"

void tgpu_init_hw(struct tgpu_card *d)
{
    u64 timeline = dma_fence_context_alloc(2);

    wr(d, REG(IRQ_ENABLE), 0);
    wr(d, REG(GLOBAL_CTRL), GPGPU_CTRL_RESET);
    d->generation = rd(d, REG(RESET_GENERATION));
    d->tail[0] = d->tail[1] = 0;
    d->timeline[0] = timeline;
    d->timeline[1] = timeline + 1;
    memcpy_toio(d->vram + CODE_VA, d->fw->data, d->fw->size);
    wr_pair(d, REG(RING_BASE_LO), 0);
    wr_pair(d, REG(COPY_RING_BASE_LO), SZ_4K);
    wr(d, REG(RING_SIZE), RING_ENTRIES);
    wr(d, REG(COPY_RING_SIZE), RING_ENTRIES);
    wr(d, REG(RING_CTRL), GPGPU_RING_ENABLE | GPGPU_RING_ASYNC);
    wr(d, REG(COPY_RING_CTRL), GPGPU_RING_ENABLE | GPGPU_RING_ASYNC);
    wr(d, REG(IRQ_ACK), ~0U);
    wr(d, REG(GLOBAL_CTRL), GPGPU_CTRL_ENABLE);
    wr(d, REG(IRQ_ENABLE), GPGPU_IRQ_KERNEL_DONE | GPGPU_IRQ_DMA_DONE |
                          GPGPU_IRQ_MANAGED_FAULT | GPGPU_IRQ_ERROR);
    rd(d, REG(GLOBAL_STATUS));
}
