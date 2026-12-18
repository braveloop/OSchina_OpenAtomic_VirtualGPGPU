// SPDX-License-Identifier: GPL-2.0
#include <linux/dma-mapping.h>
#include <linux/scatterlist.h>
#include <linux/mm.h>
#include "tgpu.h"

void tgpu_release_bo(struct tgpu_ctx *c, struct tgpu_bo *bo)
{
    bitmap_clear(c->used, bo->va / PAGE64, bo->pages);
    bitmap_clear(c->card->used, bo->phys / PAGE64, bo->pages);
    if (bo->backing)
        dma_free_coherent(&c->card->pci->dev, (size_t)bo->pages * PAGE64,
                          bo->backing, bo->dma);
    bitmap_free(bo->resident);
    kfree(bo);
}

static int tgpu_alloc(struct tgpu_ctx *c, struct tgpu_request *r)
{
    struct tgpu_card *d = c->card;
    struct tgpu_bo *bo;
    u32 pages, phys, va;
    int ret;

    if (!r->size || r->size > (u64)d->npages * PAGE64 - VRAM_RESERVED)
        return -EINVAL;
    pages = DIV_ROUND_UP_ULL(r->size, PAGE64);
    phys = bitmap_find_next_zero_area(d->used, d->npages, 0, pages, 0);
    va = bitmap_find_next_zero_area(c->used, SZ_4G / PAGE64, 0, pages, 0);
    if (phys >= d->npages || va >= SZ_4G / PAGE64)
        return -ENOSPC;
    bo = kzalloc(sizeof(*bo), GFP_KERNEL);
    if (!bo)
        return -ENOMEM;
    bo->pages = pages;
    bo->size = r->size;
    bo->phys = phys * PAGE64;
    bo->va = va * PAGE64;
    bitmap_set(d->used, phys, pages);
    bitmap_set(c->used, va, pages);
    if (r->op == TGPU_OP_MANAGED) {
        bo->resident = bitmap_zalloc(pages, GFP_KERNEL);
        bo->backing = dma_alloc_coherent(&d->pci->dev, (size_t)pages * PAGE64,
                                         &bo->dma, GFP_KERNEL);
        if (!bo->resident || !bo->backing) {
            ret = -ENOMEM;
            goto fail;
        }
    } else {
        memset_io(d->vram + bo->phys, 0, (size_t)pages * PAGE64);
    }
    ret = xa_alloc(&c->objects, &r->handle, bo, xa_limit_32b, GFP_KERNEL);
    if (ret)
        goto fail;
    tgpu_rebind(c, bo, TGPU_READ | TGPU_WRITE);
    tgpu_flush(c);
    r->gpu_va = bo->va;
    return 0;
fail:
    tgpu_release_bo(c, bo);
    return ret;
}

int tgpu_memory(struct tgpu_ctx *c, struct tgpu_request *r)
{
    struct tgpu_binding one = { r->handle, r->other }, *ops;
    struct tgpu_bo *bo;
    int ret;

    switch (r->op) {
    case TGPU_OP_ALLOC:
    case TGPU_OP_MANAGED:
        return tgpu_alloc(c, r);
    case TGPU_OP_PROTECT:
        return tgpu_bind(c, &one, 1);
    case TGPU_OP_BIND:
        if (!r->size || r->size > TGPU_BIND_MAX)
            return -EINVAL;
        ops = memdup_user(u64_to_user_ptr(r->ptr), r->size * sizeof(*ops));
        if (IS_ERR(ops))
            return PTR_ERR(ops);
        ret = tgpu_bind(c, ops, r->size);
        kfree(ops);
        return ret;
    case TGPU_OP_FREE:
        bo = xa_erase(&c->objects, r->handle);
        if (!bo)
            return -ENOENT;
        tgpu_rebind(c, bo, 0);
        tgpu_flush(c);
        tgpu_release_bo(c, bo);
        return 0;
    default:
        return -EINVAL;
    }
}

/* The queue is drained or reset synchronously before dropping the mapping.
 * DMA uses mapped nents; dma_unmap_sgtable retains orig_nents internally. */
int tgpu_copy(struct tgpu_ctx *c, struct tgpu_request *r, struct tgpu_bo *bo)
{
    struct device *dev = &c->card->pci->dev;
    bool from = r->op == TGPU_OP_D2H;
    enum dma_data_direction dir = from ? DMA_FROM_DEVICE : DMA_TO_DEVICE;
    struct sg_table sgt;
    struct scatterlist *sg;
    struct page **pages;
    unsigned int n, i;
    u64 offset = r->offset;
    long pinned;
    int ret;

    if (r->size > GPGPU_DMA_MAX_BYTES ||
        !access_ok(u64_to_user_ptr(r->ptr), r->size))
        return -EINVAL;
    if (bo->backing) {
        ret = tgpu_restore(c, bo, offset, r->size);
        if (ret)
            return ret;
        if (from)
            return copy_to_user(u64_to_user_ptr(r->ptr), bo->backing + offset,
                                 r->size) ? -EFAULT : 0;
        return copy_from_user(bo->backing + offset, u64_to_user_ptr(r->ptr),
                              r->size) ? -EFAULT : 0;
    }
    n = DIV_ROUND_UP(offset_in_page(r->ptr) + r->size, PAGE_SIZE);
    pages = kvmalloc_array(n, sizeof(*pages), GFP_KERNEL);
    if (!pages)
        return -ENOMEM;
    pinned = pin_user_pages_fast(r->ptr, n, from ? FOLL_WRITE : 0, pages);
    if (pinned != n) {
        ret = pinned < 0 ? pinned : -EFAULT;
        goto unpin;
    }
    ret = sg_alloc_table_from_pages(&sgt, pages, n, offset_in_page(r->ptr),
                                    r->size, GFP_KERNEL);
    if (ret)
        goto unpin;
    ret = dma_map_sgtable(dev, &sgt, dir, 0);
    if (ret)
        goto free_sgt;
    for_each_sgtable_dma_sg(&sgt, sg, i) {
        GPGPUCommand cmd = {
            .opcode = GPGPU_CMD_DMA, .kernel_addr = sg_dma_address(sg),
            .kernel_args = bo->phys + offset,
            .grid_dim = { sg_dma_len(sg) },
            .flags = from ? GPGPU_CMD_FLAG_DMA_FROM_VRAM : 0,
        };

        ret = tgpu_issue(c, r, &cmd, GPGPU_ENGINE_COPY);
        if (ret)
            break;
        offset += sg_dma_len(sg);
    }
    dma_unmap_sgtable(dev, &sgt, dir, 0);
free_sgt:
    sg_free_table(&sgt);
unpin:
    if (pinned > 0)
        unpin_user_pages_dirty_lock(pages, pinned, from);
    kvfree(pages);
    return ret;
}
