// SPDX-License-Identifier: GPL-2.0
#include "tgpu.h"

/* VRAM [0, 2 MiB) holds both rings and the verified RX image.
 * Each context has a private 4 KiB root and 256 lazy 4 KiB leaf tables. */
void tgpu_pte(struct tgpu_ctx *c, u32 va, u64 entry)
{
    void __iomem *mem = c->card->vram;
    u32 slot = va >> 24;
    u32 table = c->root + (slot + 1) * SZ_4K;

    if (!test_and_set_bit(slot, c->tables)) {
        memset_io(mem + table, 0, 256 * 8);
        writeq(table | GPGPU_VM_PTE_VALID, mem + c->root + slot * 8);
    }
    writeq(entry, mem + table + ((va >> 16) & 255) * 8);
}

void tgpu_flush(struct tgpu_ctx *c)
{
    struct tgpu_card *d = c->card;

    wmb();
    wr(d, REG(VM_CONTEXT_SELECT), c->id);
    wr(d, REG(VM_INVALIDATE), GPGPU_VM_INVALIDATE_CONTEXT);
    rd(d, REG(VM_CONTROL)); /* drain PCI writes before reusing VRAM */
}

void tgpu_program(struct tgpu_ctx *c)
{
    struct tgpu_card *d = c->card;
    unsigned int i;

    c->root = SZ_2M + (c->id - 1) * 0x110000;
    memset_io(d->vram + c->root, 0, 256 * 8);
    for (i = 0; i < GPU_KERNEL_COUNT; i++) {
        u32 addr = CODE_VA + i * PAGE64;

        tgpu_pte(c, addr, addr | GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_LEAF |
                 GPGPU_VM_PTE_READ | GPGPU_VM_PTE_EXEC);
    }
    wr(d, REG(VM_CONTEXT_SELECT), c->id);
    wr_pair(d, REG(VM_ROOT_LO), c->root);
    wr(d, REG(VM_GENERATION), c->generation);
    wr(d, REG(VM_CONTROL), GPGPU_VM_CONTROL_ENABLE);
    tgpu_flush(c);
}

/* No BO handle: VM_BIND and FREE must not change shared model pages.
 * The private VA reservation lasts until this context is closed. */
int tgpu_map_model(struct tgpu_ctx *c, struct tgpu_request *r)
{
    struct tgpu_card *d = c->card;
    u32 weights = DIV_ROUND_UP_ULL(d->weights.bytes, PAGE64);
    u32 table = DIV_ROUND_UP_ULL(d->sincos.bytes, PAGE64);
    u32 pages = weights + table, i, start;

    if (!weights || !table)
        return -ENODATA;
    if (!c->model_va) {
        start = bitmap_find_next_zero_area(c->used, SZ_4G / PAGE64, 0, pages, 0);
        if (start >= SZ_4G / PAGE64)
            return -ENOSPC;
        bitmap_set(c->used, start, pages);
        c->model_va = start * PAGE64;
        for (i = 0; i < pages; i++) {
            u32 phys = i < weights ? d->weights.phys + i * PAGE64 :
                       d->sincos.phys + (i - weights) * PAGE64;

            tgpu_pte(c, c->model_va + i * PAGE64, phys | GPGPU_VM_PTE_VALID |
                     GPGPU_VM_PTE_LEAF | GPGPU_VM_PTE_READ);
        }
        tgpu_flush(c);
    }
    r->gpu_va = c->model_va;
    r->size = d->weights.bytes;
    r->offset = c->model_va + weights * PAGE64;
    r->other = d->sincos.bytes;
    return 0;
}

void tgpu_map_page(struct tgpu_ctx *c, struct tgpu_bo *bo, u32 i)
{
    u64 pte = bo->phys + (u64)i * PAGE64;

    if (!bo->permissions)
        pte = 0;
    else if (bo->backing && !test_bit(i, bo->resident))
        pte |= GPGPU_VM_PTE_MANAGED;
    else
        pte |= bo->permissions | GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_LEAF;
    tgpu_pte(c, bo->va + i * PAGE64, pte);
}

void tgpu_rebind(struct tgpu_ctx *c, struct tgpu_bo *bo, u32 perms)
{
    u32 i;

    bo->permissions = perms;
    for (i = 0; i < bo->pages; i++)
        tgpu_map_page(c, bo, i);
}

/* No access from another submission while the card lock is held. Validate
 * the entire batch before touching even the first PTE. */
int tgpu_bind(struct tgpu_ctx *c, struct tgpu_binding *ops, u32 count)
{
    struct tgpu_bo *objects[TGPU_BIND_MAX];
    u32 i;

    if (!count || count > ARRAY_SIZE(objects))
        return -EINVAL;
    for (i = 0; i < count; i++) {
        objects[i] = xa_load(&c->objects, ops[i].handle);
        if (!objects[i] || (ops[i].permissions & ~(TGPU_READ | TGPU_WRITE)))
            return -EINVAL;
    }
    for (i = 0; i < count; i++)
        tgpu_rebind(c, objects[i], ops[i].permissions);
    tgpu_flush(c);
    return 0;
}
