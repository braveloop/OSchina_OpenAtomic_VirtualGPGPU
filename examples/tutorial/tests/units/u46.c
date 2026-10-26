#include "bo.h"
#include "task.h"
#include "tu_trace.h"
#include <rvos/mmio.h>

#ifndef TU_TRACE
#define TU_TRACE 0
#endif

static TuTask owner;
static DmaBuffer bounce;
static GPGPUTraceRecord record;

static int read_copy_trace(u32 card, const TuEngineTicket *ticket,
                           TuEngineTrace *trace)
{
    volatile u32 *mmio = (volatile u32 *)tu_devices[card].bar[0].addr;
    u32 words[TU_ENGINE_TRACE_BYTES / sizeof(u32)];
    u32 at = TU_REG_COPY_TRACE / sizeof(u32);
    u64 first = (u64)mmio[at] | ((u64)mmio[at + 1U] << 32);

    if (!first || (first & 1U))
        return -1;
    mmio_acquire();
    for (u32 i = 0; i < TU_ENGINE_TRACE_BYTES / sizeof(u32); ++i)
        words[i] = mmio[at + i];
    mmio_acquire();
    if (first != ((u64)mmio[at] | ((u64)mmio[at + 1U] << 32)) ||
        first != ((u64)words[0] | ((u64)words[1] << 32)))
        return -1;
    trace->stamp = first;
    trace->reset_generation = words[2];
    trace->engine = words[3];
    trace->engine_seq = (u64)words[4] | ((u64)words[5] << 32);
    trace->global_seq = (u64)words[6] | ((u64)words[7] << 32);
    trace->begin_ns = (u64)words[8] | ((u64)words[9] << 32);
    trace->end_ns = (u64)words[10] | ((u64)words[11] << 32);
    trace->status = words[12];
    return trace->engine == TU_ENGINE_COPY &&
           trace->reset_generation == ticket->reset_generation &&
           trace->engine_seq == ticket->engine_seq &&
           trace->global_seq == ticket->global_seq &&
           trace->status == TU_ENGINE_TRACE_DONE &&
           trace->begin_ns && trace->end_ns > trace->begin_ns &&
           !words[13] && !words[14] && !words[15] ? 0 : -1;
}

int tu_test_unit46(void)
{
    if (tu_trace_engine_id(TU_ENGINE_COPY) != GPGPU_ENGINE_COPY ||
        tu_trace_engine_id(TU_ENGINE_COMPUTE) != GPGPU_ENGINE_COMPUTE ||
        tu_trace_engine_id(2U) != ~0U ||
        tu_run_user_unit(46U) != 0 ||
        dma_alloc_pages(0, &bounce) != 0)
        return -1;
    for (u32 card = 0; card < tu_device_count; ++card) {
        TuBoTransfer transfer = {0};
        TuBoCopyLease lease = {0};
        TuEngineTrace trace = {0};
        TuContext *owned_context = NULL;
        u64 context = 0, bo = 0;

        owner.slot = 0U;
        owner.generation = 0x4400U + card;
        memset(bounce.cpu_addr, 0x44, 256U);
        if (tu_context_create(&owner, card, &context) != TU_UAPI_OK ||
            tu_bo_create(&owner, context, 65536ULL, &bo) != TU_UAPI_OK ||
            tu_context_acquire(&owner, context,
                               &owned_context) != TU_UAPI_OK ||
            tu_bo_copy_acquire(&owner, owned_context, bo, 0U, 256U,
                               &lease) != TU_UAPI_OK ||
            tu_bo_copy_submit(&lease, 0U, bounce.phys_addr, 256U,
                              false, &transfer) != TU_UAPI_OK ||
            tu_bo_transfer_wait(&transfer) != TU_UAPI_OK ||
            !transfer.quiet)
            return -1;
        if (read_copy_trace(card, &transfer.engine_ticket, &trace))
            return -1;
        tu_bo_copy_release(&lease);
        tu_context_put(owned_context);
        memset(&record, 0, sizeof(record));
        record.magic = GPGPU_TRACE_MAGIC;
        record.version = GPGPU_TRACE_VERSION;
        record.size = GPGPU_TRACE_RECORD_SIZE;
        record.stage = GPGPU_TRACE_ENGINE_BEGIN;
        record.work_kind = GPGPU_TRACE_WORK_COPY;
        record.device_id = card;
        record.engine_id = tu_trace_engine_id(trace.engine);
        record.reset_generation = trace.reset_generation;
        record.seqno = trace.global_seq;
        record.host_ns = trace.begin_ns;
        if (record.engine_id != GPGPU_ENGINE_COPY ||
            record.seqno != transfer.engine_ticket.global_seq ||
            record.host_ns == 0U)
            return -1;
#if TU_TRACE
        tu_puts("TU U46 TRACE card="); tu_print_dec(card);
        tu_puts(" generation="); tu_print_dec(record.reset_generation);
        tu_puts(" seq="); tu_print_dec(record.seqno);
        tu_puts(" engine="); tu_print_dec(record.engine_id);
        tu_puts(" begin="); tu_print_dec(trace.begin_ns);
        tu_puts(" end="); tu_print_dec(trace.end_ns);
        tu_puts("\n");
#endif
        if (tu_bo_destroy(&owner, context, bo) != TU_UAPI_OK ||
            tu_context_destroy(&owner, context) != TU_UAPI_OK)
            return -1;
    }
    dma_free_pages(&bounce);
#if TU_TRACE
    tu_puts("TU U46 TRACE ON version=1 records-per-card=5\n");
#else
    tu_puts("TU U46 TRACE OFF version=1\n");
#endif
    tu_puts("TU U46 CHECK timeline-v1=1 engine-map=1 cards=");
    tu_print_dec(tu_device_count);
    tu_puts("\n");
    return 0;
}
