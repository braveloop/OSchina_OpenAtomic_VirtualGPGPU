// SPDX-License-Identifier: GPL-2.0
#include <drm/drm_drv.h>
#include "tgpu.h"

int tgpu_open(struct drm_device *drm, struct drm_file *file)
{
    struct tgpu_card *d = container_of(drm, struct tgpu_card, drm);
    struct tgpu_ctx *c;
    int idx, ret = 0;

    c = kzalloc(sizeof(*c), GFP_KERNEL);
    if (!c)
        return -ENOMEM;
    if (!drm_dev_enter(drm, &idx)) {
        kfree(c);
        return -ENODEV;
    }
    mutex_lock(&d->lock);
    c->id = find_next_zero_bit(&d->contexts, GPGPU_VM_MAX_CONTEXTS, 1);
    if (READ_ONCE(d->stopping) || d->offline || c->id >= GPGPU_VM_MAX_CONTEXTS) {
        ret = c->id >= GPGPU_VM_MAX_CONTEXTS ? -EBUSY : -ENODEV;
        kfree(c);
    } else {
        set_bit(c->id, &d->contexts);
        c->card = d;
        c->generation = d->generation;
        xa_init_flags(&c->objects, XA_FLAGS_ALLOC1);
        bitmap_set(c->used, 0, USER_VA / PAGE64);
        tgpu_program(c);
        file->driver_priv = c;
    }
    mutex_unlock(&d->lock);
    drm_dev_exit(idx);
    return ret;
}

void tgpu_close(struct drm_device *drm, struct drm_file *file)
{
    struct tgpu_ctx *c = file->driver_priv;
    struct tgpu_card *d = c->card;
    struct tgpu_bo *bo;
    unsigned long index;

    mutex_lock(&d->lock);
    if (!d->offline && c->generation == d->generation) {
        wr(d, REG(VM_CONTEXT_SELECT), c->id);
        wr(d, REG(VM_CONTROL), 0);
        tgpu_flush(c);
    }
    xa_for_each(&c->objects, index, bo)
        tgpu_release_bo(c, bo);
    xa_destroy(&c->objects);
    clear_bit(c->id, &d->contexts);
    mutex_unlock(&d->lock);
    kfree(c);
}
