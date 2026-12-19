// SPDX-License-Identifier: GPL-2.0
#include <linux/dma-mapping.h>
#include "tgpu.h"
#define CREATE_TRACE_POINTS
#include "tgpu_trace.h"

/* The device consumes one coherent record synchronously on TRACE_COMMIT.
 * Serialize that small transfer with IRQ writers, never a whole job. */
void tgpu_trace_send(struct tgpu_card *d, const GPGPUTraceRecord *source,
                     u16 stage, int status)
{
    unsigned long flags;
    GPGPUTraceRecord *m = d->mailbox;

    if (!m)
        return;
    static_assert(sizeof(*m) == GPGPU_TRACE_RECORD_SIZE);
    spin_lock_irqsave(&d->irq_lock, flags);
    *m = *source;
    m->magic = GPGPU_TRACE_MAGIC;
    m->version = GPGPU_TRACE_VERSION;
    m->size = sizeof(*m);
    m->guest_tick = ktime_get_ns();
    m->stage = stage;
    m->status = status;
    wr_pair(d, REG(TRACE_GPA_LO), d->mailbox_dma);
    dma_wmb();
    wr(d, REG(TRACE_COMMIT), GPGPU_TRACE_MAGIC);
    rd(d, REG(TRACE_STATUS));
    spin_unlock_irqrestore(&d->irq_lock, flags);
}

static const char *tgpu_name(struct dma_fence *f)
{
    return "tgpu";
}

static const struct dma_fence_ops tgpu_ops = {
    .get_driver_name = tgpu_name,
    .get_timeline_name = tgpu_name,
};

struct tgpu_fence {
    struct dma_fence base;
    spinlock_t lock;
};

static bool changed(struct tgpu_card *d, u32 done, u64 seq)
{
    return rd(d, REG(RESET_GENERATION)) != d->generation ||
           rd(d, REG(ERROR_STATUS)) || rd(d, REG(MANAGED_FAULT_STATUS)) ||
           rd_pair(d, done) >= seq;
}

int tgpu_issue(struct tgpu_ctx *c, struct tgpu_request *r, GPGPUCommand *cmd, u32 eng)
{
    struct tgpu_card *d = c->card;
    u32 done = eng ? REG(COPY_COMPLETED_SEQ_LO) : REG(COMPLETED_SEQ_LO);
    u32 fault = eng ? REG(COPY_FAULT_SEQ_LO) : REG(FAULT_SEQ_LO);
    u32 tail = eng ? REG(COPY_RING_TAIL) : REG(RING_TAIL);
    u32 head = eng ? REG(COPY_RING_HEAD) : REG(RING_HEAD);
    u32 index = d->tail[eng];
    unsigned long deadline = jiffies + 10 * HZ;
    GPGPUTraceRecord record = {
        .context_id = c->id, .reset_generation = c->generation,
        .engine_id = eng, .stream_id = r->stream, .work_id = r->ticket,
        .task_id = task_pid_nr(current), .opcode = cmd->opcode,
        .work_kind = eng ? GPGPU_TRACE_WORK_COPY : GPGPU_TRACE_WORK_COMPUTE_RV32,
    };
    struct tgpu_fence *f;
    int ret = 0;

    /* A single ioctl can publish multiple chunks. Finish only the one
     * already accepted when shutdown closes admission. */
    if (READ_ONCE(d->stopping))
        return -ESHUTDOWN;
    if (cmd->opcode == GPGPU_CMD_INDIRECT)
        record.work_kind = GPGPU_TRACE_WORK_NONE;
    else if (!eng && (cmd->shared_mem_size & GPGPU_FAST_KERNEL_MASK) == GPGPU_FAST_KERNEL_MAGIC)
        record.work_kind = GPGPU_TRACE_WORK_COMPUTE_HOST_FAST;
    if (index == U32_MAX)
        return -EOVERFLOW;
    if (index - rd(d, head) >= RING_ENTRIES)
        return -EBUSY;
    f = kzalloc(sizeof(*f), GFP_KERNEL);
    if (!f)
        return -ENOMEM;
    r->seqno = ((u64)d->generation << 32) | (index + 1);
    record.seqno = r->seqno;
    record.dispatch_id = (r->seqno << 1) | eng;
    spin_lock_init(&f->lock);
    dma_fence_init(&f->base, &tgpu_ops, &f->lock, d->timeline[eng], r->seqno);
    cmd->version = GPGPU_CMD_VERSION;
    cmd->flags |= GPGPU_CMD_FLAG_VM | c->id;
    cmd->seqno = r->seqno;
    memcpy_toio(d->vram + eng * SZ_4K + (index % RING_ENTRIES) * sizeof(*cmd),
                cmd, sizeof(*cmd));
    wmb();
    tgpu_trace_send(d, &record, GPGPU_TRACE_RING_PUBLISH, 0);
    wr(d, tail, ++d->tail[eng]);
    trace_tgpu_job("doorbell", pci_dev_id(d->pci), c->generation, c->id,
                   r->stream, r->ticket, eng, r->seqno, 0);
    writel(d->tail[eng], d->doorbell + eng * 4);

    for (;;) {
        wait_event_timeout(d->wait, changed(d, done, r->seqno),
                           msecs_to_jiffies(20));
        if (rd(d, REG(RESET_GENERATION)) != c->generation ||
            rd(d, REG(ERROR_STATUS)) || rd_pair(d, fault) == r->seqno) {
            ret = -EIO;
            break;
        }
        if (rd_pair(d, done) >= r->seqno) {
            dma_rmb();
            break;
        }
        if (time_after_eq(jiffies, deadline)) {
            ret = -ETIMEDOUT;
            break;
        }
        if (rd(d, REG(MANAGED_FAULT_STATUS))) {
            ret = tgpu_fault(c, r->seqno);
            if (ret)
                break;
        }
    }
    if (ret) {
        /* Device reset joins the old workers before unpinning any mapping. */
        dev_err(&d->pci->dev, "ctx=%u seq=%llu error=%x ret=%d, resetting\n",
                c->id, r->seqno, rd(d, REG(ERROR_STATUS)), ret);
        tgpu_init_hw(d);
        dma_fence_set_error(&f->base, ret);
    }
    dma_fence_signal(&f->base);
    tgpu_trace_send(d, &record, GPGPU_TRACE_FENCE_OBSERVED, ret);
    trace_tgpu_job("fence_done", pci_dev_id(d->pci), c->generation, c->id,
                   r->stream, r->ticket, eng, r->seqno, ret);
    dma_fence_put(&f->base);
    return ret;
}

/* Host Fast multiplexes a selector into shared_mem_size. Only accept
 * model operators on a privileged, explicitly mapped benchmark context.
 * QEMU validates each referenced GPUVA and its permissions before use. */
static bool tgpu_fast_valid(struct tgpu_ctx *c, struct tgpu_request *r, struct tgpu_bo *bo)
{
    if (!c->model_va || !capable(CAP_SYS_RAWIO) || bo->backing ||
        r->offset % 64 || bo->size - r->offset < 64 ||
        (r->shared_bytes & GPGPU_FAST_KERNEL_MASK) != GPGPU_FAST_KERNEL_MAGIC)
        return false;
    switch (r->shared_bytes & ~GPGPU_FAST_KERNEL_MASK) {
    case GPGPU_FAST_EMBEDDING:
        return r->kernel_id == GPU_KERNEL_EMBEDDING_LOOKUP;
    case GPGPU_FAST_RMSNORM:
        return r->kernel_id == GPU_KERNEL_RMSNORM;
    case GPGPU_FAST_ROPE:
        return r->kernel_id == GPU_KERNEL_ROPE;
    case GPGPU_FAST_KV_APPEND:
        return r->kernel_id == GPU_KERNEL_MEMCPY_DEV;
    case GPGPU_FAST_ATTN_DECODE:
        return r->kernel_id == GPU_KERNEL_QKT_DECODE;
    case GPGPU_FAST_QKV_PROJ:
    case GPGPU_FAST_GEMM_BIAS:
    case GPGPU_FAST_MLP_DOWN_RESIDUAL:
    case GPGPU_FAST_LM_HEAD_ARGMAX:
        return r->kernel_id == GPU_KERNEL_GEMM;
    default:
        return false;
    }
}

static int tgpu_dispatch(struct tgpu_ctx *c, struct tgpu_bo *bo,
                         struct tgpu_request *r, GPGPUCommand *cmd)
{
    u64 threads = 1, blocks = 1;
    int i;

    if (r->kernel_id >= GPU_KERNEL_COUNT || r->offset >= bo->size ||
        (r->shared_bytes > GPGPU_MAX_SHARED_MEM && !tgpu_fast_valid(c, r, bo)) ||
        !(bo->permissions & TGPU_READ) || r->offset % 4)
        return -EINVAL;
    *cmd = (GPGPUCommand) {
        .version = GPGPU_CMD_VERSION, .opcode = GPGPU_CMD_DISPATCH,
        .kernel_addr = CODE_VA + r->kernel_id * PAGE64,
        .kernel_args = bo->va + r->offset,
        .shared_mem_size = r->shared_bytes,
        .flags = GPGPU_CMD_FLAG_VM | c->id,
    };
    for (i = 0; i < 3; i++) {
        threads *= r->block[i];
        blocks *= r->grid[i];
        if (!threads || threads > GPGPU_MAX_THREADS_PER_BLOCK ||
            !blocks || blocks > GPGPU_MAX_GRID_BLOCKS)
            return -EINVAL;
        cmd->block_dim[i] = r->block[i];
        cmd->grid_dim[i] = r->grid[i];
    }
    return 0;
}

/* Reuse coherent storage only under the card mutex. tgpu_issue waits
 * for each outer fence or resets the engine before it returns. */
static int tgpu_batch(struct tgpu_ctx *c, struct tgpu_bo *bo, struct tgpu_request *r)
{
    struct tgpu_card *d = c->card;
    struct tgpu_fast_op *ops;
    u32 i;
    int ret = 0;

    if (!bo || !r->size || r->size > TGPU_BATCH_MAX)
        return -EINVAL;
    if (!c->model_va || !capable(CAP_SYS_RAWIO))
        return -EPERM;
    if (!d->batch) {
        d->batch = dmam_alloc_coherent(&d->pci->dev, TGPU_BATCH_MAX * sizeof(*d->batch),
                                       &d->batch_dma, GFP_KERNEL);
        if (!d->batch)
            return -ENOMEM;
    }
    ops = memdup_user(u64_to_user_ptr(r->ptr), r->size * sizeof(*ops));
    if (IS_ERR(ops))
        return PTR_ERR(ops);
    /* Preflight every entry, even those destined for later IBs. A malformed
     * tail must never allow a valid prefix to reach the device. */
    for (i = 0; i < r->size; i++) {
        struct tgpu_request launch = {
            .kernel_id = ops[i].kernel_id,
            .offset = ops[i].arg_offset,
            .shared_bytes = GPGPU_FAST_KERNEL_MAGIC | ops[i].selector,
            .grid = { ops[i].blocks, 1, 1 }, .block = { 32, 1, 1 },
        };

        if ((ops[i].selector & GPGPU_FAST_KERNEL_MASK) ||
            tgpu_dispatch(c, bo, &launch, &d->batch[i])) {
            ret = -EINVAL;
            break;
        }
    }
    kfree(ops);
    if (ret)
        return ret;

    dma_wmb();
    for (i = 0; i < r->size; i += GPGPU_IB_MAX_COMMANDS) {
        GPGPUCommand outer = {
            .opcode = GPGPU_CMD_INDIRECT,
            .kernel_addr = d->batch_dma + i * sizeof(*d->batch),
            .grid_dim = { min_t(u32, r->size - i, GPGPU_IB_MAX_COMMANDS) },
        };

        ret = tgpu_issue(c, r, &outer, GPGPU_ENGINE_COMPUTE);
        if (ret)
            break;
    }
    return ret;
}

int tgpu_submit(struct tgpu_ctx *c, struct tgpu_request *r)
{
    struct tgpu_bo *bo = xa_load(&c->objects, r->handle), *src;
    GPGPUCommand cmd = {};

    if (r->op == TGPU_OP_FAST_BATCH)
        return tgpu_batch(c, bo, r);
    if (!bo || r->offset >= bo->size || r->size > bo->size - r->offset)
        return -EINVAL;
    if (r->op == TGPU_OP_LAUNCH) {
        int ret = tgpu_dispatch(c, bo, r, &cmd);

        if (ret)
            return ret;
        return tgpu_issue(c, r, &cmd, GPGPU_ENGINE_COMPUTE);
    }
    if (!r->size || !(bo->permissions & (r->op == TGPU_OP_D2H ? TGPU_READ : TGPU_WRITE)))
        return -EACCES;
    if (r->op != TGPU_OP_D2D)
        return tgpu_copy(c, r, bo);

    src = xa_load(&c->objects, r->other);
    if (!src || src == bo || src->backing || bo->backing ||
        !(src->permissions & TGPU_READ) || r->ptr >= src->size ||
        r->size > src->size - r->ptr || r->size > GPGPU_DMA_MAX_BYTES)
        return -EINVAL;
    cmd.opcode = GPGPU_CMD_D2D;
    cmd.kernel_addr = src->va + r->ptr;
    cmd.kernel_args = bo->va + r->offset;
    cmd.grid_dim[0] = r->size;
    return tgpu_issue(c, r, &cmd, GPGPU_ENGINE_COPY);
}
