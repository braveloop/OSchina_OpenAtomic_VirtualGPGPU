/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TGPU_H
#define TGPU_H
#include <linux/dma-fence.h>
#include <linux/pci.h>
#include <linux/firmware.h>
#include <linux/sizes.h>
#include <linux/xarray.h>
#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include "tgpu_regs.h"
#include <tgpu_uapi.h>
#include <gpgpu_trace.h>

#define PAGE64 SZ_64K
#define VRAM_RESERVED SZ_16M
#define CODE_VA SZ_64K
#define USER_VA SZ_16M
#define RING_ENTRIES 64
#define REG(x) GPGPU_REG_ ## x

struct tgpu_card {
    struct drm_device drm;
    struct pci_dev *pci;
    void __iomem *ctrl, *vram, *doorbell;
    const struct firmware *fw;
    GPGPUTraceRecord *mailbox;
    dma_addr_t mailbox_dma;
    GPGPUCommand *batch;
    dma_addr_t batch_dma;
    struct mutex lock; /* serializes device state, not shared between cards */
    spinlock_t irq_lock;
    wait_queue_head_t wait;
    unsigned long contexts;
    DECLARE_BITMAP(used, SZ_4G / PAGE64);
    struct {
        u32 phys, bytes;
    } weights, sincos;
    u32 npages, generation, tail[2];
    u64 timeline[2];
    bool offline;
    bool stopping;       /* final removal/shutdown, never reopened by AER */
    bool irq_quiesced;   /* under irq_lock, including a late MSI-X */
};
struct tgpu_bo {
    u32 va, phys, pages, permissions;
    u64 size;
    void *backing;
    dma_addr_t dma;
    unsigned long *resident;
};
struct tgpu_ctx {
    struct tgpu_card *card;
    struct xarray objects;
    u32 id, root, generation, model_va;
    DECLARE_BITMAP(tables, 256);
    DECLARE_BITMAP(used, SZ_4G / PAGE64);
};

static inline u64 tgpu_page_entry(const struct tgpu_bo *bo, u32 i)
{
    u64 pte = bo->phys + (u64)i * PAGE64;

    if (!bo->permissions)
        pte = 0;
    else if (bo->backing && !test_bit(i, bo->resident))
        pte |= GPGPU_VM_PTE_MANAGED;
    else
        pte |= bo->permissions | GPGPU_VM_PTE_VALID | GPGPU_VM_PTE_LEAF;
    return pte;
}

/* The cursors are absolute, only the VRAM slot index wraps. */
static inline bool tgpu_ring_full(u32 tail, u32 head)
{
    return tail - head >= RING_ENTRIES;
}

static inline u32 rd(struct tgpu_card *d, u32 reg)
{
    return readl(d->ctrl + reg);
}
static inline void wr(struct tgpu_card *d, u32 reg, u32 value)
{
    writel(value, d->ctrl + reg);
}
static inline void wr_pair(struct tgpu_card *d, u32 reg, u64 value)
{
    wr(d, reg, lower_32_bits(value));
    wr(d, reg + 4, upper_32_bits(value));
}
static inline u64 rd_pair(struct tgpu_card *d, u32 reg)
{
    u32 low = rd(d, reg);
    return ((u64)rd(d, reg + 4) << 32) | low;
}
void tgpu_trace_send(struct tgpu_card *, const GPGPUTraceRecord *, u16, int);
extern const struct pci_error_handlers tgpu_aer;
int tgpu_load_firmware(struct tgpu_card *);
int tgpu_map_model(struct tgpu_ctx *, struct tgpu_request *);
void tgpu_program(struct tgpu_ctx *);
void tgpu_flush(struct tgpu_ctx *);
void tgpu_pte(struct tgpu_ctx *, u32, u64);
void tgpu_map_page(struct tgpu_ctx *, struct tgpu_bo *, u32);
void tgpu_rebind(struct tgpu_ctx *, struct tgpu_bo *, u32);
void tgpu_release_bo(struct tgpu_ctx *, struct tgpu_bo *);
int tgpu_bind(struct tgpu_ctx *, struct tgpu_binding *, u32);
int tgpu_issue(struct tgpu_ctx *, struct tgpu_request *, GPGPUCommand *, u32);
int tgpu_copy(struct tgpu_ctx *, struct tgpu_request *, struct tgpu_bo *);
int tgpu_open(struct drm_device *, struct drm_file *);
void tgpu_close(struct drm_device *, struct drm_file *);
int tgpu_memory(struct tgpu_ctx *, struct tgpu_request *);
void tgpu_init_hw(struct tgpu_card *);
irqreturn_t tgpu_irq(int, void *);
int tgpu_submit(struct tgpu_ctx *, struct tgpu_request *);
int tgpu_fault(struct tgpu_ctx *, u64);
int tgpu_restore(struct tgpu_ctx *, struct tgpu_bo *, u64, u64);
#endif
