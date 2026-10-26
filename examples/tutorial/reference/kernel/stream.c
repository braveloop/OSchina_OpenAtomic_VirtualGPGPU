#include "stream.h"
#if TU_HAS_UNIT_30
#include "module.h"
#endif
#include "task.h"
#include "tu_contract.h"
#if TU_HAS_UNIT_33
#include "copy.h"
#endif
#if TU_HAS_UNIT_18
#include "pool.h"
#endif
#if TU_HAS_UNIT_38
#include "graph.h"
#endif
#if TU_HAS_UNIT_31
#include "event.h"
#define TU_STREAM_ENTRY_WAIT 1U
#endif
#if TU_HAS_UNIT_30
#define TU_STREAM_ENTRY_JOB 0U
#endif
#if TU_HAS_UNIT_33
#define TU_STREAM_ENTRY_COPY 2U
#endif
#if TU_HAS_UNIT_18
#define TU_STREAM_ENTRY_FREE 3U
#endif
#if TU_HAS_UNIT_40
#define TU_STREAM_ENTRY_GRAPH 4U
#endif

typedef struct TuStreamEntry {
    u64 job;
    u64 tail;
    u64 order;
#if TU_HAS_UNIT_31
    TuEventSnapshot *snapshot;
#endif
#if TU_HAS_UNIT_31 || TU_HAS_UNIT_18
    u32 kind;
#endif
#if TU_HAS_UNIT_18
    TuPoolFreeToken free;
#endif
} TuStreamEntry;

typedef struct TuStream {
    TuTask *owner;
    TuContext *context;
    u64 context_handle;
    u64 resource_epoch;
    u64 accepted_tail;
    u64 retired_tail;
    u64 first_error_seq;
    u32 generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 device;
    u32 head;
    u32 count;
    u32 internal_refs;
    int first_error;
    bool active;
#if TU_HAS_UNIT_31 || TU_HAS_UNIT_18
    u64 canceled_tail;
    u64 canceled_first;
#endif
#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
    bool closing;
#endif
    TuStreamEntry fifo[TU_STREAM_FIFO_CAPACITY];
} TuStream;

typedef struct TuStreamCard {
    TuStream *active_stream;
    TuTask *sync_owner;
    u64 active_job;
    u64 sync_job;
    u64 next_order;
#if TU_HAS_UNIT_36
    TuStream *copy_stream;
    u64 copy_job;
#endif
} TuStreamCard;

static TuStream tu_streams[TU_STREAM_CAPACITY];
static TuStreamCard tu_stream_cards[TU_CARD_COUNT];
#if TU_HAS_UNIT_32
static u64 tu_exit_cancel_jobs;
static u64 tu_exit_cancel_waits;
#if TU_HAS_UNIT_60
static u64 tu_exit_cancel_graphs;
#endif
#endif
#if TU_HAS_UNIT_18
static u64 tu_exit_cancel_frees;
static u64 tu_retired_frees;

u64 tu_stream_exit_cancel_free_count(void)
{
    return tu_exit_cancel_frees;
}

u64 tu_stream_free_retire_count(void)
{
    return tu_retired_frees;
}
#endif

#if TU_HAS_UNIT_32
u64 tu_stream_exit_cancel_job_count(void)
{
    return tu_exit_cancel_jobs;
}

u64 tu_stream_exit_cancel_wait_count(void)
{
    return tu_exit_cancel_waits;
}
#if TU_HAS_UNIT_60
u64 tu_stream_exit_cancel_graph_count(void)
{
    return tu_exit_cancel_graphs;
}
#endif
#endif

bool tu_stream_device_busy(u32 device)
{
    if (device >= tu_device_count || device >= TU_CARD_COUNT)
        return false;
    if (tu_stream_cards[device].active_job ||
        tu_stream_cards[device].sync_job)
        return true;
#if TU_HAS_UNIT_36
    if (tu_stream_cards[device].copy_job)
        return true;
#endif
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i)
        if (tu_streams[i].active && tu_streams[i].device == device &&
            tu_streams[i].count)
            return true;
    return false;
}

static TuStream *tu_stream_owned(TuTask *owner, u64 handle)
{
    u32 slot = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuStream *stream;

    if (!owner || !generation || !slot || slot > TU_STREAM_CAPACITY)
        return NULL;
    stream = &tu_streams[slot - 1U];
    if (!stream->active || stream->generation != generation ||
        stream->owner_slot != owner->slot ||
        stream->owner_generation != owner->generation)
        return NULL;
    return stream;
}

static u64 tu_stream_handle(TuStream *stream)
{
    return ((u64)stream->generation << 32) |
           (u32)(stream - tu_streams + 1U);
}

static int tu_stream_identity(TuStream *stream)
{
    TuContext *current;
    int status = tu_context_acquire(stream->owner,
                                     stream->context_handle, &current);

    if (status != TU_UAPI_OK)
        return status;
    status = current == stream->context &&
             tu_context_resource_epoch(current) == stream->resource_epoch ?
             TU_UAPI_OK : TU_UAPI_STALE;
    tu_context_put(current);
    return status;
}

#if TU_HAS_UNIT_38
int tu_stream_capture_check(TuTask *owner, u64 handle,
                            TuContext *expected)
{
    TuStream *stream = tu_stream_owned(owner, handle);

    if (!stream || stream->context != expected)
        return TU_UAPI_STALE;
    if (stream->closing || stream->count ||
        tu_stream_cards[stream->device].sync_job)
        return TU_UAPI_BUSY;
    return tu_stream_identity(stream);
}
#endif

static int tu_stream_prefix(TuStream *stream, u64 tail)
{
    if (stream->retired_tail < tail)
        return TU_UAPI_NOT_READY;
    if (stream->first_error_seq && stream->first_error_seq <= tail)
        return stream->first_error;
    return TU_UAPI_OK;
}

#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
static void tu_stream_note_error(TuStream *stream, u64 tail, int result)
{
    if (result != TU_UAPI_OK &&
        (!stream->first_error_seq || tail < stream->first_error_seq)) {
        stream->first_error_seq = tail;
        stream->first_error = result;
    }
}
#endif

#if TU_HAS_UNIT_31
int tu_stream_prefix_capture(TuTask *owner, u64 handle,
                             TuContext *expected, TuStreamPrefix *prefix)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    TuContext *context;
    u32 device;
    u64 generation;
    int status;

    if (!prefix || !expected)
        return TU_UAPI_INVALID;
    if (!stream || stream->context != expected)
        return TU_UAPI_STALE;
    status = tu_context_acquire(owner, stream->context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    if (context != expected ||
        tu_context_resource_epoch(context) != stream->resource_epoch) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
    status = tu_context_info(owner, stream->context_handle, &device,
                              &generation);
    if (status != TU_UAPI_OK) {
        tu_context_put(context);
        return status;
    }
    if (device != stream->device) {
        tu_context_put(context);
        return TU_UAPI_STALE;
    }
    if (stream->internal_refs == ~0U) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    *prefix = (TuStreamPrefix){0};
    prefix->source = stream;
    prefix->owner = owner;
    prefix->context = context;
    prefix->context_handle = stream->context_handle;
    prefix->tail = stream->accepted_tail;
    prefix->resource_epoch = stream->resource_epoch;
    prefix->device_generation = generation;
    prefix->owner_slot = owner->slot;
    prefix->owner_generation = owner->generation;
    ++stream->internal_refs;
    return TU_UAPI_OK;
}

static void tu_stream_prefix_detach(TuStreamPrefix *prefix)
{
    if (prefix && prefix->source) {
        if (!prefix->source->internal_refs)
            panic("tutorial Stream prefix reference underflow");
        --prefix->source->internal_refs;
        prefix->source = NULL;
    }
}

void tu_stream_prefix_put(TuStreamPrefix *prefix)
{
    if (!prefix)
        return;
    tu_stream_prefix_detach(prefix);
    if (prefix->context) {
        tu_context_put(prefix->context);
        prefix->context = NULL;
    }
}

int tu_stream_prefix_poll(TuStreamPrefix *prefix)
{
    int status;

    if (!prefix)
        return TU_UAPI_INVALID;
    if (prefix->terminal)
        return prefix->result;
    if (!prefix->source)
        return TU_UAPI_EXECUTION;
    if (!prefix->owner || !prefix->context ||
        prefix->owner->slot != prefix->owner_slot ||
        prefix->owner->generation != prefix->owner_generation)
        status = TU_UAPI_STALE;
    else {
        TuContext *current;
        u32 device;
        u64 generation;

        status = tu_context_validate_identity(prefix->owner,
                                               prefix->context_handle,
                                               &current);
        if (status == TU_UAPI_OK) {
            status = tu_context_info(prefix->owner,
                                      prefix->context_handle, &device,
                                      &generation);
            if (status == TU_UAPI_OK &&
                (current != prefix->context ||
                 tu_context_resource_epoch(current) !=
                     prefix->resource_epoch ||
                 generation != prefix->device_generation ||
                 device != prefix->source->device))
                status = TU_UAPI_STALE;
        }
    }
    if (status != TU_UAPI_OK)
        goto terminal;
    status = tu_stream_prefix(prefix->source, prefix->tail);
    if (status == TU_UAPI_NOT_READY)
        return status;
terminal:
    if (status == TU_UAPI_OK || status < 0) {
        prefix->terminal = true;
        prefix->result = status;
        tu_stream_prefix_detach(prefix);
    }
    return status;
}
#endif

int tu_stream_create(TuTask *owner, u64 context_handle, u64 *handle)
{
    TuStream *stream = NULL;
    TuContext *context;
    u32 generation;
    int status;

    if (!owner || !handle)
        return TU_UAPI_INVALID;
    *handle = 0;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i)
        if (!tu_streams[i].active && tu_streams[i].generation != ~0U) {
            stream = &tu_streams[i];
            break;
        }
    if (!stream) {
        tu_context_put(context);
        return TU_UAPI_NO_MEMORY;
    }
    generation = stream->generation + 1U;
    *stream = (TuStream){0};
    stream->generation = generation;
    stream->owner = owner;
    stream->context = context; /* Strong until empty Destroy/scope cleanup. */
    stream->context_handle = context_handle;
    stream->resource_epoch = tu_context_resource_epoch(context);
    stream->owner_slot = owner->slot;
    stream->owner_generation = owner->generation;
    stream->device = tu_context_device(context);
    stream->active = true;
    *handle = tu_stream_handle(stream);
    return TU_UAPI_OK;
}

int tu_stream_destroy(TuTask *owner, u64 handle)
{
    TuStream *stream = tu_stream_owned(owner, handle);

    if (!stream)
        return TU_UAPI_STALE;
    if (stream->count || stream->internal_refs)
        return TU_UAPI_BUSY; /* Unlike CUDA, no deferred Destroy. */
    tu_context_put(stream->context);
    stream->context = NULL;
    stream->active = false;
    return TU_UAPI_OK;
}

int tu_stream_query(TuTask *owner, u64 handle)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    int status;

    if (!stream)
        return TU_UAPI_STALE;
    status = tu_stream_identity(stream);
    if (status != TU_UAPI_OK)
        return status;
    return tu_stream_prefix(stream, stream->accepted_tail);
}

int tu_stream_wait_result(TuTask *owner, u64 handle, u64 tail)
{
    TuStream *stream = tu_stream_owned(owner, handle);

    if (!stream || tail > stream->accepted_tail)
        return TU_UAPI_STALE;
    return tu_stream_prefix(stream, tail);
}

int tu_stream_sync(TuTask *owner, u64 handle)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    u64 tail;
    int status;

    if (!stream)
        return TU_UAPI_STALE;
    status = tu_stream_identity(stream);
    if (status != TU_UAPI_OK)
        return status;
    tail = stream->accepted_tail; /* Immutable prefix for this Sync call. */
    if (stream->internal_refs == ~0U)
        return TU_UAPI_NO_MEMORY;
    ++stream->internal_refs;
#if TU_HAS_UNIT_30
    status = tu_stream_prefix(stream, tail);
    if (status == TU_UAPI_NOT_READY)
        status = tu_task_wait_gpu_stream(owner, handle, tail);
#else
    status = TU_UAPI_NOT_READY;
    for (u32 spin = 0; spin < 20000000U; ++spin) {
        if (tu_stream_progress() != TU_UAPI_OK) {
            status = TU_UAPI_EXECUTION;
            break;
        }
        status = tu_stream_prefix(stream, tail);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status == TU_UAPI_NOT_READY)
        status = TU_UAPI_TIMEOUT;
#endif
    --stream->internal_refs;
    return status;
}

#if TU_HAS_UNIT_30
int tu_stream_launch_async(TuTask *owner, u64 context_handle, u64 handle,
                            u64 function, const void *params,
                            u32 param_bytes, u32 grid, u32 block,
                            u32 shared_bytes)
{
#if TU_HAS_UNIT_38
    if (tu_graph_capturing(owner))
        return tu_graph_capture_kernel(owner, context_handle, handle,
                                        function, params, param_bytes,
                                        grid, block, shared_bytes);
#endif
    TuStream *stream = tu_stream_owned(owner, handle);
    TuStreamCard *card;
    u64 job;
    u32 device;
    u32 index;
    int status;

    if (!stream || stream->context_handle != context_handle)
        return TU_UAPI_STALE;
    status = tu_stream_identity(stream);
    if (status != TU_UAPI_OK)
        return status;
#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
    if (stream->closing)
        return TU_UAPI_BUSY;
#endif
    card = &tu_stream_cards[stream->device];
    if (card->sync_job)
        return TU_UAPI_BUSY;
    if (stream->count == TU_STREAM_FIFO_CAPACITY)
        return TU_UAPI_BUSY;
    if (stream->accepted_tail == ~0ULL || card->next_order == ~0ULL)
        return TU_UAPI_NO_MEMORY;
    status = tu_module_job_prepare(owner, context_handle, function, params,
                                    param_bytes, grid, block, shared_bytes,
                                    &job, &device);
    if (status != TU_UAPI_OK)
        return status;
    if (device != stream->device) {
        tu_module_job_cancel(job);
        return TU_UAPI_STALE;
    }
    index = (stream->head + stream->count) % TU_STREAM_FIFO_CAPACITY;
    stream->fifo[index] = (TuStreamEntry){job,
                                         ++stream->accepted_tail,
                                         ++card->next_order};
    ++stream->count;
    return TU_UAPI_OK;
}
#endif

#if TU_HAS_UNIT_40
int tu_stream_graph_launch_async(TuTask *owner, u64 exec, u64 handle)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    TuStreamCard *card;
    u64 job;
    u32 device;
    u32 index;
    int status;

    if (!stream)
        return TU_UAPI_STALE;
    status = tu_stream_identity(stream);
    if (status != TU_UAPI_OK)
        return status;
    if (stream->closing)
        return TU_UAPI_BUSY;
    card = &tu_stream_cards[stream->device];
    if (card->sync_job || stream->count == TU_STREAM_FIFO_CAPACITY)
        return TU_UAPI_BUSY;
    if (stream->accepted_tail == ~0ULL || card->next_order == ~0ULL)
        return TU_UAPI_NO_MEMORY;
    status = tu_graph_job_prepare(owner, exec, &job, &device);
    if (status != TU_UAPI_OK)
        return status;
    if (device != stream->device ||
        !tu_graph_job_context_matches(job, stream->context)) {
        (void)tu_graph_job_cancel(job);
        return TU_UAPI_STALE;
    }
    index = (stream->head + stream->count) % TU_STREAM_FIFO_CAPACITY;
    stream->fifo[index] = (TuStreamEntry){job,
                                          ++stream->accepted_tail,
                                          ++card->next_order,
                                          NULL,
                                          TU_STREAM_ENTRY_GRAPH};
    ++stream->count;
    return TU_UAPI_OK;
}
#endif

#if TU_HAS_UNIT_33
static int tu_stream_copy_accept(TuTask *owner, u64 context, u64 handle,
                                  const TuCopyAsync *linear,
                                  const TuCopy2DAsync *rectangle
#if TU_HAS_UNIT_35
                                  , const TuCopyD2DAsync *device_copy
#endif
                                  )
{
    TuStream *stream;
    TuStreamCard *card;
    u64 job;
    u32 device;
    u32 index;
    int status;

#if TU_HAS_UNIT_35
    if ((!!linear + !!rectangle + !!device_copy) != 1)
#else
    if ((!linear && !rectangle) || (linear && rectangle))
#endif
        return TU_UAPI_INVALID;
    stream = tu_stream_owned(owner, handle);
    if (!stream || stream->context_handle != context)
        return TU_UAPI_STALE;
    status = tu_stream_identity(stream);
    if (status != TU_UAPI_OK)
        return status;
    if (stream->closing)
        return TU_UAPI_BUSY;
    card = &tu_stream_cards[stream->device];
    if (card->sync_job || stream->count == TU_STREAM_FIFO_CAPACITY)
        return TU_UAPI_BUSY;
    if (stream->accepted_tail == ~0ULL || card->next_order == ~0ULL)
        return TU_UAPI_NO_MEMORY;
#if TU_HAS_UNIT_35
    status = device_copy ? tu_copy_job_prepare_d2d(owner, device_copy,
                                                    &job, &device) :
             rectangle ? tu_copy_job_prepare_2d(owner, rectangle,
                                                 &job, &device) :
                         tu_copy_job_prepare(owner, linear, &job, &device);
#elif TU_HAS_UNIT_34
    status = rectangle ? tu_copy_job_prepare_2d(owner, rectangle,
                                                &job, &device) :
                         tu_copy_job_prepare(owner, linear, &job, &device);
#else
    status = tu_copy_job_prepare(owner, linear, &job, &device);
#endif
    if (status != TU_UAPI_OK)
        return status;
    if (device != stream->device) {
        tu_copy_job_cancel(job);
        return TU_UAPI_STALE;
    }
    index = (stream->head + stream->count) % TU_STREAM_FIFO_CAPACITY;
    stream->fifo[index] = (TuStreamEntry){job, ++stream->accepted_tail,
                                         ++card->next_order, NULL,
                                         TU_STREAM_ENTRY_COPY};
    ++stream->count;
    return TU_UAPI_OK;
}

int tu_stream_copy_async(TuTask *owner, const TuCopyAsync *request)
{
    if (!request)
        return TU_UAPI_INVALID;
#if TU_HAS_UNIT_38
    if (tu_graph_capturing(owner))
        return tu_graph_capture_copy(owner, request);
#endif
    return tu_stream_copy_accept(owner, request->context, request->stream,
                                  request, NULL
#if TU_HAS_UNIT_35
                                  , NULL
#endif
                                  );
}

#if TU_HAS_UNIT_34
int tu_stream_copy_2d_async(TuTask *owner, const TuCopy2DAsync *request)
{
    if (!request)
        return TU_UAPI_INVALID;
    return tu_stream_copy_accept(owner, request->context, request->stream,
                                  NULL, request
#if TU_HAS_UNIT_35
                                  , NULL
#endif
                                  );
}
#endif
#if TU_HAS_UNIT_35
int tu_stream_copy_d2d_async(TuTask *owner, const TuCopyD2DAsync *request)
{
    if (!request)
        return TU_UAPI_INVALID;
    return tu_stream_copy_accept(owner, request->context, request->stream,
                                  NULL, NULL, request);
}
#endif
#endif

#if TU_HAS_UNIT_18
int tu_stream_pool_free_async(TuTask *owner,
                               const TuPoolFreeAsync *request)
{
    TuStream *stream;
    TuStreamCard *card;
    TuPoolFreeToken token = {0};
    TuStreamEntry *entry;
    u32 index;
    int status;

    if (!request)
        return TU_UAPI_INVALID;
    stream = tu_stream_owned(owner, request->stream);
    if (!stream || stream->context_handle != request->context)
        return TU_UAPI_STALE;
    status = tu_stream_identity(stream);
    if (status != TU_UAPI_OK)
        return status;
    if (stream->closing)
        return TU_UAPI_BUSY;
    card = &tu_stream_cards[stream->device];
    if (card->sync_job || stream->count == TU_STREAM_FIFO_CAPACITY)
        return TU_UAPI_BUSY;
    if (stream->accepted_tail == ~0ULL || card->next_order == ~0ULL)
        return TU_UAPI_NO_MEMORY;
    status = tu_pool_free_async_prepare(owner, request->context,
                                         request->pool, request->block,
                                         &token);
    if (status != TU_UAPI_OK)
        return status;
    index = (stream->head + stream->count) % TU_STREAM_FIFO_CAPACITY;
    entry = &stream->fifo[index];
    *entry = (TuStreamEntry){0};
    entry->free = token;
    entry->tail = ++stream->accepted_tail;
    entry->order = ++card->next_order;
    entry->kind = TU_STREAM_ENTRY_FREE;
    ++stream->count;
    return TU_UAPI_OK;
}
#endif

#if TU_HAS_UNIT_31
int tu_stream_wait_event(TuTask *owner, u64 handle,
                          TuContext *expected, TuEventSnapshot *snapshot)
{
#if TU_HAS_UNIT_38
    if (tu_graph_capturing(owner))
        return tu_graph_invalidate(owner, TU_UAPI_NOT_SUPPORTED);
#endif
    TuStream *stream = tu_stream_owned(owner, handle);
    TuStreamCard *card;
    u32 index;
    int status;

    if (!stream || !expected || stream->context != expected)
        return TU_UAPI_STALE;
    status = tu_stream_identity(stream);
    if (status != TU_UAPI_OK)
        return status;
#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
    if (stream->closing)
        return TU_UAPI_BUSY;
#endif
    card = &tu_stream_cards[stream->device];
    if (card->sync_job || stream->count == TU_STREAM_FIFO_CAPACITY)
        return TU_UAPI_BUSY;
    if (stream->accepted_tail == ~0ULL || card->next_order == ~0ULL)
        return TU_UAPI_NO_MEMORY;
    index = (stream->head + stream->count) % TU_STREAM_FIFO_CAPACITY;
    if (snapshot)
        tu_event_snapshot_get(snapshot);
    stream->fifo[index] = (TuStreamEntry){0, ++stream->accepted_tail,
                                         ++card->next_order, snapshot,
                                         TU_STREAM_ENTRY_WAIT};
    ++stream->count;
    return TU_UAPI_OK;
}

#endif

#if TU_HAS_UNIT_31 || TU_HAS_UNIT_18
static void tu_stream_cancel_entry(TuStreamEntry *entry)
{
#if TU_HAS_UNIT_31
    if (entry->kind == TU_STREAM_ENTRY_WAIT) {
        if (entry->snapshot)
            tu_event_snapshot_put(entry->snapshot);
        return;
    }
#endif
#if TU_HAS_UNIT_18
    if (entry->kind == TU_STREAM_ENTRY_FREE) {
        tu_pool_free_async_cancel(&entry->free);
        return;
    }
#endif
#if TU_HAS_UNIT_33
    if (entry->kind == TU_STREAM_ENTRY_COPY) {
        if (tu_copy_job_cancel(entry->job) != TU_UAPI_OK)
            panic("tutorial queued Copy cancel failed");
        return;
    }
#endif
#if TU_HAS_UNIT_40
    if (entry->kind == TU_STREAM_ENTRY_GRAPH) {
        if (tu_graph_job_cancel(entry->job) != TU_UAPI_OK)
            panic("tutorial queued Graph cancel failed");
        return;
    }
#endif
#if TU_HAS_UNIT_30
    if (entry->kind == TU_STREAM_ENTRY_JOB) {
        if (tu_module_job_cancel(entry->job) != TU_UAPI_OK)
            panic("tutorial queued Job cancel failed");
        return;
    }
#endif
    panic("tutorial unknown Stream FIFO kind");
}

#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
static void tu_stream_cancel_suffix(TuStream *stream, u32 keep,
                                    int result, bool owner_exit)
{
    u64 first;

    if (keep > stream->count)
        panic("tutorial Stream cancel prefix exceeds FIFO");
    if (keep == stream->count)
        return;
    first = stream->fifo[(stream->head + keep) %
                         TU_STREAM_FIFO_CAPACITY].tail;
    for (u32 j = keep; j < stream->count; ++j) {
        TuStreamEntry *entry = &stream->fifo[(stream->head + j) %
                                             TU_STREAM_FIFO_CAPACITY];

#if TU_HAS_UNIT_32
        bool released_wait = entry->kind == TU_STREAM_ENTRY_WAIT &&
                             entry->snapshot != NULL;
        bool released_job = entry->kind == TU_STREAM_ENTRY_JOB;
#endif
#if TU_HAS_UNIT_60
        bool released_graph = entry->kind == TU_STREAM_ENTRY_GRAPH;
#endif
#if TU_HAS_UNIT_18
        bool released_free = entry->kind == TU_STREAM_ENTRY_FREE &&
                             entry->free.active;
#endif

        tu_stream_cancel_entry(entry);
        if (owner_exit) {
#if TU_HAS_UNIT_32
            if (released_wait)
                ++tu_exit_cancel_waits;
            if (released_job)
                ++tu_exit_cancel_jobs;
#endif
#if TU_HAS_UNIT_60
            if (released_graph)
                ++tu_exit_cancel_graphs;
#endif
#if TU_HAS_UNIT_18
            if (released_free)
                ++tu_exit_cancel_frees;
#endif
        }
    }
    tu_stream_note_error(stream, first, result);
    if (keep) {
        stream->canceled_first = first;
        stream->canceled_tail = stream->accepted_tail;
    } else {
        stream->retired_tail = stream->accepted_tail;
    }
    stream->count = keep;
}

int tu_stream_cancel_queued(TuTask *owner, u64 handle)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    u32 keep;
    int status;

    if (!stream)
        return TU_UAPI_STALE;
    status = tu_stream_identity(stream);
    if (status != TU_UAPI_OK)
        return status;
    stream->closing = true;
    keep = tu_stream_cards[stream->device].active_stream == stream ? 1U : 0U;
#if TU_HAS_UNIT_36
    if (tu_stream_cards[stream->device].copy_stream == stream)
        keep = 1U;
#endif
    tu_stream_cancel_suffix(stream, keep, TU_UAPI_CANCELLED, false);
    return TU_UAPI_OK;
}
#endif

static bool tu_stream_retire_controls(u32 device)
{
    bool changed = false;

    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];

        if (!stream->active || stream->device != device ||
            tu_stream_cards[device].active_stream == stream
#if TU_HAS_UNIT_36
            || tu_stream_cards[device].copy_stream == stream
#endif
            )
            continue;
        while (stream->count) {
            TuStreamEntry *entry = &stream->fifo[stream->head];
            int status;

#if TU_HAS_UNIT_31
            if (entry->kind != TU_STREAM_ENTRY_WAIT
#if TU_HAS_UNIT_18
                && entry->kind != TU_STREAM_ENTRY_FREE
#endif
                )
                break;
#else
            if (entry->kind != TU_STREAM_ENTRY_FREE)
                break;
#endif
#if TU_HAS_UNIT_18
            if (entry->kind == TU_STREAM_ENTRY_FREE)
                status = tu_pool_free_async_poll(&entry->free);
            else
#endif
#if TU_HAS_UNIT_31
            {
                status = tu_stream_identity(stream);
            if (status == TU_UAPI_NOT_READY)
                status = TU_UAPI_STALE;
            if (status == TU_UAPI_OK)
                status = entry->snapshot ?
                         tu_event_wait_result(entry->snapshot) :
                         TU_UAPI_OK;
            }
#else
                status = TU_UAPI_EXECUTION; /* Only FREE exists before Event. */
#endif
            if (status == TU_UAPI_NOT_READY)
                break;
#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
            tu_stream_note_error(stream, entry->tail, status);
#else
            if (status != TU_UAPI_OK && !stream->first_error_seq) {
                stream->first_error_seq = entry->tail;
                stream->first_error = status;
            }
#endif
            tu_stream_cancel_entry(entry);
            stream->retired_tail = entry->tail;
            stream->head = (stream->head + 1U) %
                           TU_STREAM_FIFO_CAPACITY;
            --stream->count;
#if TU_HAS_UNIT_18
            if (entry->kind == TU_STREAM_ENTRY_FREE &&
                status == TU_UAPI_OK)
                ++tu_retired_frees;
#endif
            changed = true;
            if (status != TU_UAPI_OK) {
#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
                tu_stream_cancel_suffix(stream, 0U, status, false);
#else
                while (stream->count) {
                    entry = &stream->fifo[stream->head];
                    tu_stream_cancel_entry(entry);
                    stream->retired_tail = entry->tail;
                    stream->head = (stream->head + 1U) %
                                   TU_STREAM_FIFO_CAPACITY;
                    --stream->count;
                }
#endif
                break;
            }
        }
    }
    return changed;
}
#endif

#if TU_HAS_UNIT_30
#if !TU_HAS_UNIT_36
static TuStream *tu_stream_next(u32 device)
{
    TuStream *next = NULL;
    u64 order = ~0ULL;

    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];

        if (!stream->active || stream->device != device || !stream->count)
            continue;
#if TU_HAS_UNIT_31
        if (stream->fifo[stream->head].kind == TU_STREAM_ENTRY_WAIT
#if TU_HAS_UNIT_18
            || stream->fifo[stream->head].kind == TU_STREAM_ENTRY_FREE
#endif
            )
            continue;
#elif TU_HAS_UNIT_18
        if (stream->fifo[stream->head].kind == TU_STREAM_ENTRY_FREE)
            continue;
#endif
        if (stream->fifo[stream->head].order < order) {
            next = stream;
            order = stream->fifo[stream->head].order;
        }
    }
    return next;
}
#else
static TuStream *tu_stream_next_engine(u32 device, bool copy)
{
    TuStream *next = NULL;
    u64 order = ~0ULL;
    TuStreamCard *card = &tu_stream_cards[device];

    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];
        TuStreamEntry *entry;

        if (!stream->active || stream->device != device || !stream->count ||
            card->active_stream == stream || card->copy_stream == stream)
            continue;
        entry = &stream->fifo[stream->head];
        if (copy ? entry->kind != TU_STREAM_ENTRY_COPY :
                   entry->kind != TU_STREAM_ENTRY_JOB
#if TU_HAS_UNIT_40
                   && entry->kind != TU_STREAM_ENTRY_GRAPH
#endif
                   )
            continue;
        if (entry->order < order) {
            next = stream;
            order = entry->order;
        }
    }
    return next;
}

static int tu_stream_retire_engine(TuStreamCard *card, bool copy)
{
    TuStream *stream = copy ? card->copy_stream : card->active_stream;
    u64 job = copy ? card->copy_job : card->active_job;
    TuStreamEntry *entry;
    int status;
    int result;

    if (!job || !stream)
        return TU_UAPI_OK;
    if (!stream->count)
        return TU_UAPI_EXECUTION;
    entry = &stream->fifo[stream->head];
    if (entry->job != job ||
        (copy ? entry->kind != TU_STREAM_ENTRY_COPY :
                entry->kind != TU_STREAM_ENTRY_JOB
#if TU_HAS_UNIT_40
                && entry->kind != TU_STREAM_ENTRY_GRAPH
#endif
                ))
        return TU_UAPI_EXECUTION;
    status = copy ? tu_copy_job_poll(job) :
#if TU_HAS_UNIT_40
             entry->kind == TU_STREAM_ENTRY_GRAPH ?
             tu_graph_job_poll(job) :
#endif
             tu_module_job_poll(job);
    if (status == TU_UAPI_NOT_READY)
        return TU_UAPI_OK;
    status = copy ? tu_copy_job_reap(job, &result) :
#if TU_HAS_UNIT_40
             entry->kind == TU_STREAM_ENTRY_GRAPH ?
             tu_graph_job_reap(job, &result) :
#endif
             tu_module_job_reap(job, &result);
    if (status != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    stream->retired_tail = entry->tail;
    tu_stream_note_error(stream, entry->tail, result);
    stream->head = (stream->head + 1U) % TU_STREAM_FIFO_CAPACITY;
    --stream->count;
    if (stream->canceled_tail) {
        stream->retired_tail = stream->canceled_tail;
        stream->canceled_tail = 0;
        stream->canceled_first = 0;
    }
    if (copy) {
        card->copy_job = 0;
        card->copy_stream = NULL;
    } else {
        card->active_job = 0;
        card->active_stream = NULL;
    }
    tu_event_progress();
    return TU_UAPI_OK;
}

static int tu_stream_start_engine(TuStreamCard *card, u32 device, bool copy)
{
    TuStream *next;
    u64 job;
    int status;

    if (copy ? card->copy_job : (card->active_job || card->sync_job))
        return TU_UAPI_OK;
    next = tu_stream_next_engine(device, copy);
    if (!next)
        return TU_UAPI_OK;
    job = next->fifo[next->head].job;
    status = copy ? tu_copy_job_start(job) :
#if TU_HAS_UNIT_40
             next->fifo[next->head].kind == TU_STREAM_ENTRY_GRAPH ?
             tu_graph_job_start(job) :
#endif
             tu_module_job_start(job);
    if (status == TU_UAPI_BUSY)
        return TU_UAPI_OK; /* Accepted FIFO head retains its sequence/refs. */
    if (status != TU_UAPI_OK)
        return TU_UAPI_EXECUTION;
    if (copy) {
        card->copy_job = job;
        card->copy_stream = next;
    } else {
        card->active_job = job;
        card->active_stream = next;
    }
    return TU_UAPI_OK;
}
#endif
#endif

int tu_stream_progress(void)
{
#if !TU_HAS_UNIT_30
    /* The first Stream chapter owns only FREE controls, no Module engine. */
    for (u32 device = 0; device < tu_device_count; ++device)
        while (tu_stream_retire_controls(device)) {}
#else
#if TU_HAS_UNIT_31
    tu_event_progress();
#endif
#if TU_HAS_UNIT_36
    for (u32 device = 0; device < tu_device_count; ++device) {
        TuStreamCard *card = &tu_stream_cards[device];

        if (tu_stream_retire_engine(card, false) != TU_UAPI_OK ||
            tu_stream_retire_engine(card, true) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
        while (tu_stream_retire_controls(device)) {}
        if (tu_stream_start_engine(card, device, false) != TU_UAPI_OK ||
            tu_stream_start_engine(card, device, true) != TU_UAPI_OK)
            return TU_UAPI_EXECUTION;
    }
#else
    for (u32 device = 0; device < tu_device_count; ++device) {
        TuStreamCard *card = &tu_stream_cards[device];
        int status;

        if (card->active_job) {
#if TU_HAS_UNIT_33
            if (card->active_stream &&
                card->active_stream->fifo[card->active_stream->head].kind ==
                    TU_STREAM_ENTRY_COPY)
                status = tu_copy_job_poll(card->active_job);
            else
#endif
                status = tu_module_job_poll(card->active_job);
            if (status != TU_UAPI_NOT_READY) {
                if (card->active_stream) {
                    TuStream *stream = card->active_stream;
                    TuStreamEntry *entry = &stream->fifo[stream->head];
                    int result;

                    if (!stream->count || entry->job != card->active_job)
                        return TU_UAPI_EXECUTION;
#if TU_HAS_UNIT_33
                    if (entry->kind == TU_STREAM_ENTRY_COPY)
                        status = tu_copy_job_reap(card->active_job,
                                                   &result);
                    else
#endif
                        status = tu_module_job_reap(card->active_job,
                                                     &result);
                    if (status != TU_UAPI_OK)
                        return TU_UAPI_EXECUTION;
                    stream->retired_tail = entry->tail;
#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
                    tu_stream_note_error(stream, entry->tail, result);
#else
                    if (result != TU_UAPI_OK && !stream->first_error_seq) {
                        stream->first_error_seq = entry->tail;
                        stream->first_error = result;
                    }
#endif
                    stream->head = (stream->head + 1U) %
                                   TU_STREAM_FIFO_CAPACITY;
                    --stream->count;
#if TU_HAS_UNIT_31 || TU_HAS_UNIT_18
                    if (stream->canceled_tail) {
#if !TU_HAS_UNIT_32
                        if (!stream->first_error_seq) {
                            stream->first_error_seq =
                                stream->canceled_first;
                            stream->first_error = TU_UAPI_EXECUTION;
                        }
#endif
                        stream->retired_tail = stream->canceled_tail;
                        stream->canceled_tail = 0;
                        stream->canceled_first = 0;
                    }
#endif
                }
                card->active_job = 0;
                card->active_stream = NULL;
#if TU_HAS_UNIT_31
                tu_event_progress();
#endif
            }
        }
#if TU_HAS_UNIT_31 || TU_HAS_UNIT_18
        /* WAIT heads do not own the physical card.  Retire every ready
         * dependency before choosing the next executable Job. */
        while (tu_stream_retire_controls(device)) {}
#endif
        if (card->active_job || card->sync_job)
            continue;
        TuStream *next = tu_stream_next(device);

        if (next) {
            card->active_stream = next;
            card->active_job = next->fifo[next->head].job;
#if TU_HAS_UNIT_33
            if (next->fifo[next->head].kind == TU_STREAM_ENTRY_COPY)
                status = tu_copy_job_start(card->active_job);
            else
#endif
                status = tu_module_job_start(card->active_job);
            if (status == TU_UAPI_BUSY) {
                card->active_job = 0;
                card->active_stream = NULL;
            } else if (status != TU_UAPI_OK) {
                return TU_UAPI_EXECUTION;
            }
        }
    }
#endif
#endif
    return TU_UAPI_OK;
}

#if TU_HAS_UNIT_30
int tu_stream_launch_sync(TuTask *owner, u64 context_handle,
                           u64 function, const void *params,
                           u32 param_bytes, u32 grid, u32 block,
                           u32 shared_bytes)
{
    TuStreamCard *card;
    TuContext *context;
    u64 job;
    u32 device;
    int status;
    int result;

    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    device = tu_context_device(context);
    tu_context_put(context);
    card = &tu_stream_cards[device];
    if (card->active_job || card->sync_job
#if TU_HAS_UNIT_36
        || card->copy_job
#endif
        )
        return TU_UAPI_BUSY;
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i)
        if (tu_streams[i].active && tu_streams[i].device == device &&
            tu_streams[i].count)
            return TU_UAPI_BUSY;
    status = tu_module_job_prepare(owner, context_handle, function, params,
                                    param_bytes, grid, block, shared_bytes,
                                    &job, &device);
    if (status != TU_UAPI_OK)
        return status;
    card = &tu_stream_cards[device];
    /* One hart: no queue can interleave after the preflight. */
    card->sync_job = job;
    card->sync_owner = owner;
    card->active_job = job;
    status = tu_module_job_start(job);
    if (status == TU_UAPI_BUSY)
        panic("tutorial synchronous Module workspace busy");
    for (u32 spin = 0; spin < 20000000U; ++spin) {
        if (tu_stream_progress() != TU_UAPI_OK)
            return TU_UAPI_EXECUTION; /* Keep the Job on unknown quiet. */
        status = tu_module_job_poll(job);
        if (status != TU_UAPI_NOT_READY)
            break;
    }
    if (status == TU_UAPI_NOT_READY)
        return TU_UAPI_TIMEOUT; /* Keep the Job and both holds live. */
    if (tu_module_job_reap(job, &result) != TU_UAPI_OK)
        return TU_UAPI_EXECUTION; /* Retain card ownership on unknown quiet. */
    card->active_job = 0;
    card->sync_job = 0;
    card->sync_owner = NULL;
    return result;
}
#endif

int tu_stream_cancel_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];
        TuStreamCard *card;
        u32 keep;

        if (!stream->active || stream->owner_slot != owner->slot ||
            stream->owner_generation != owner->generation)
            continue;
        card = &tu_stream_cards[stream->device];
        keep = card->active_stream == stream ? 1U : 0U;
#if TU_HAS_UNIT_36
        if (card->copy_stream == stream)
            keep = 1U;
#endif
#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
        stream->closing = true;
        tu_stream_cancel_suffix(stream, keep, TU_UAPI_CANCELLED, true);
#else
#if TU_HAS_UNIT_31
        u64 canceled_first = keep < stream->count ?
                             stream->fifo[(stream->head + keep) %
                                          TU_STREAM_FIFO_CAPACITY].tail : 0;
#endif
        for (u32 j = keep; j < stream->count; ++j) {
            u32 index = (stream->head + j) % TU_STREAM_FIFO_CAPACITY;

#if TU_HAS_UNIT_31
            tu_stream_cancel_entry(&stream->fifo[index]);
#else
            if (tu_module_job_cancel(stream->fifo[index].job) != TU_UAPI_OK)
                return TU_UAPI_EXECUTION;
#endif
        }
#if TU_HAS_UNIT_31
        if (canceled_first) {
            if (keep) {
                stream->canceled_first = canceled_first;
                stream->canceled_tail = stream->accepted_tail;
            } else {
                if (!stream->first_error_seq) {
                    stream->first_error_seq = canceled_first;
                    stream->first_error = TU_UAPI_EXECUTION;
                }
                stream->retired_tail = stream->accepted_tail;
            }
        }
#endif
        stream->count = keep;
#endif
    }
    return TU_UAPI_OK;
}

bool tu_stream_owner_quiet(TuTask *owner)
{
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i)
        if (tu_streams[i].active &&
            tu_streams[i].owner_slot == owner->slot &&
            tu_streams[i].owner_generation == owner->generation &&
            tu_streams[i].count)
            return false;
    for (u32 device = 0; device < tu_device_count; ++device)
        if (tu_stream_cards[device].sync_job &&
            tu_stream_cards[device].sync_owner == owner)
            return false;
    return true;
}

int tu_stream_drop_owner(TuTask *owner)
{
    if (!tu_stream_owner_quiet(owner))
        return TU_UAPI_BUSY;
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];

        if (stream->active && stream->owner_slot == owner->slot &&
            stream->owner_generation == owner->generation) {
            int status = tu_stream_destroy(owner,
                                           tu_stream_handle(stream));

            if (status != TU_UAPI_OK)
                return status;
        }
    }
    return TU_UAPI_OK;
}

int tu_stream_scope_preflight(TuContext *context)
{
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i)
        if (tu_streams[i].active && tu_streams[i].context == context &&
            (tu_streams[i].count || tu_streams[i].internal_refs))
            return TU_UAPI_BUSY;
    return TU_UAPI_OK;
}

int tu_stream_scope_drop(TuContext *context)
{
    int status = tu_stream_scope_preflight(context);

    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];

        if (stream->active && stream->context == context) {
            status = tu_stream_destroy(stream->owner,
                                        tu_stream_handle(stream));
            if (status != TU_UAPI_OK)
                return status;
        }
    }
    return TU_UAPI_OK;
}
