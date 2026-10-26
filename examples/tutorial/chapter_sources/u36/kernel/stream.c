#include "stream.h"
#include "module.h"
#include "task.h"
#include "tu_contract.h"
#include "pool.h"
#include "bo.h"
#include "event.h"
#include "copy.h"
#define TU_STREAM_ENTRY_WAIT 1U
#define TU_STREAM_ENTRY_JOB 0U
#define TU_STREAM_ENTRY_COPY 2U
#define TU_STREAM_ENTRY_FREE 3U

typedef struct TuStreamEntry {
    u64 job;
    u64 tail;
    u64 order;
    TuEventSnapshot *snapshot;
    u32 kind;
    TuPoolFreeToken free;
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
    u64 canceled_tail;
    u64 canceled_first;
    bool closing;
    TuStreamEntry fifo[TU_STREAM_FIFO_CAPACITY];
} TuStream;

typedef struct TuStreamCard {
    TuStream *active_stream;
    TuTask *sync_owner;
    u64 active_job;
    u64 sync_job;
    u64 next_order;
    TuStream *copy_stream;
    u64 copy_job;
} TuStreamCard;

static TuStream tu_streams[TU_STREAM_CAPACITY];
static TuStreamCard tu_stream_cards[TU_CARD_COUNT];
static u64 tu_exit_cancel_jobs;
static u64 tu_exit_cancel_waits;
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

u64 tu_stream_exit_cancel_job_count(void)
{
    return tu_exit_cancel_jobs;
}

u64 tu_stream_exit_cancel_wait_count(void)
{
    return tu_exit_cancel_waits;
}


bool tu_stream_device_busy(u32 device)
{
    if (device >= tu_device_count || device >= TU_CARD_COUNT)
        return false;
    if (tu_stream_cards[device].active_job ||
        tu_stream_cards[device].sync_job ||
        tu_stream_cards[device].copy_job)
        return true;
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


static int tu_stream_prefix(TuStream *stream, u64 tail)
{
    if (stream->retired_tail < tail)
        return TU_UAPI_NOT_READY;
    if (stream->first_error_seq && stream->first_error_seq <= tail)
        return stream->first_error;
    return TU_UAPI_OK;
}

static void tu_stream_note_error(TuStream *stream, u64 tail, int result)
{
    if (result != TU_UAPI_OK &&
        (!stream->first_error_seq || tail < stream->first_error_seq)) {
        stream->first_error_seq = tail;
        stream->first_error = result;
    }
}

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


int tu_stream_create(TuTask *owner, u64 context_handle, u64 *handle)
{
    TuStream *stream = NULL;
    TuContext *context;
    TuRing *ring;
    u32 generation;
    int status;

    if (!owner || !handle)
        return TU_UAPI_INVALID;
    *handle = 0;
    status = tu_context_acquire(owner, context_handle, &context);
    if (status != TU_UAPI_OK)
        return status;
    ring = tu_bo_device_ring(tu_context_device(context));
    if (!ring) {
        tu_context_put(context);
        return TU_UAPI_NOT_READY;
    }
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

    if (!stream)
        return TU_UAPI_STALE;
    if (tail > stream->accepted_tail)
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
    status = tu_stream_prefix(stream, tail);
    if (status == TU_UAPI_NOT_READY)
        status = tu_task_wait_gpu_stream(owner, handle, tail);
    --stream->internal_refs;
    return status;
}

int tu_stream_launch_async(TuTask *owner, u64 context_handle, u64 handle,
                            u64 function, const void *params,
                            u32 param_bytes, u32 grid, u32 block,
                            u32 shared_bytes)
{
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
    if (stream->closing)
        return TU_UAPI_BUSY;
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

static int tu_stream_copy_accept(TuTask *owner, u64 context, u64 handle,
                                  const TuCopyAsync *linear,
                                  const TuCopy2DAsync *rectangle,
                                  const TuCopyD2DAsync *device_copy)
{
    TuStream *stream;
    TuStreamCard *card;
    u64 job;
    u32 device;
    u32 index;
    int status;

    if ((!!linear + !!rectangle + !!device_copy) != 1)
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
    status = device_copy ? tu_copy_job_prepare_d2d(owner, device_copy,
                                                    &job, &device) :
             rectangle ? tu_copy_job_prepare_2d(owner, rectangle,
                                                 &job, &device) :
                         tu_copy_job_prepare(owner, linear, &job, &device);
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
    return tu_stream_copy_accept(owner, request->context, request->stream,
                                  request, NULL, NULL);
}

int tu_stream_copy_2d_async(TuTask *owner,
                            const TuCopy2DAsync *request)
{
    if (!request)
        return TU_UAPI_INVALID;
    return tu_stream_copy_accept(owner, request->context, request->stream,
                                  NULL, request, NULL);
}

int tu_stream_copy_d2d_async(TuTask *owner,
                             const TuCopyD2DAsync *request)
{
    if (!request)
        return TU_UAPI_INVALID;
    return tu_stream_copy_accept(owner, request->context, request->stream,
                                  NULL, NULL, request);
}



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

int tu_stream_wait_event(TuTask *owner, u64 handle,
                          TuContext *expected, TuEventSnapshot *snapshot)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    TuStreamCard *card;
    u32 index;
    int status;

    if (!stream || !expected || stream->context != expected)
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
    index = (stream->head + stream->count) % TU_STREAM_FIFO_CAPACITY;
    if (snapshot)
        tu_event_snapshot_get(snapshot);
    stream->fifo[index] = (TuStreamEntry){0, ++stream->accepted_tail,
                                         ++card->next_order, snapshot,
                                         TU_STREAM_ENTRY_WAIT};
    ++stream->count;
    return TU_UAPI_OK;
}


static void tu_stream_cancel_entry(TuStreamEntry *entry)
{
    if (entry->kind == TU_STREAM_ENTRY_WAIT) {
        if (entry->snapshot)
            tu_event_snapshot_put(entry->snapshot);
        return;
    }
    if (entry->kind == TU_STREAM_ENTRY_FREE) {
        tu_pool_free_async_cancel(&entry->free);
        return;
    }
    if (entry->kind == TU_STREAM_ENTRY_COPY) {
        if (tu_copy_job_cancel(entry->job) != TU_UAPI_OK)
            panic("tutorial queued Copy cancel failed");
        return;
    }
    if (entry->kind == TU_STREAM_ENTRY_JOB) {
        if (tu_module_job_cancel(entry->job) != TU_UAPI_OK)
            panic("tutorial queued Job cancel failed");
        return;
    }
    panic("tutorial unknown Stream FIFO kind");
}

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

        bool released_wait = entry->kind == TU_STREAM_ENTRY_WAIT &&
                             entry->snapshot != NULL;
        bool released_job = entry->kind == TU_STREAM_ENTRY_JOB;
        bool released_free = entry->kind == TU_STREAM_ENTRY_FREE &&
                             entry->free.active;

        tu_stream_cancel_entry(entry);
        if (owner_exit) {
            if (released_wait)
                ++tu_exit_cancel_waits;
            if (released_job)
                ++tu_exit_cancel_jobs;
            if (released_free)
                ++tu_exit_cancel_frees;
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
    if (tu_stream_cards[stream->device].copy_stream == stream)
        keep = 1U;
    tu_stream_cancel_suffix(stream, keep, TU_UAPI_CANCELLED, false);
    return TU_UAPI_OK;
}

static bool tu_stream_retire_controls(u32 device)
{
    bool changed = false;

    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];

        if (!stream->active || stream->device != device ||
            tu_stream_cards[device].active_stream == stream ||
            tu_stream_cards[device].copy_stream == stream
            )
            continue;
        while (stream->count) {
            TuStreamEntry *entry = &stream->fifo[stream->head];
            int status;

            if (entry->kind != TU_STREAM_ENTRY_WAIT &&
                entry->kind != TU_STREAM_ENTRY_FREE)
                break;
            if (entry->kind == TU_STREAM_ENTRY_FREE)
                status = tu_pool_free_async_poll(&entry->free);
            else {
                status = tu_stream_identity(stream);
                if (status == TU_UAPI_NOT_READY)
                    status = TU_UAPI_STALE;
                if (status == TU_UAPI_OK)
                    status = entry->snapshot ?
                             tu_event_wait_result(entry->snapshot) :
                             TU_UAPI_OK;
            }
            if (status == TU_UAPI_NOT_READY)
                break;
            tu_stream_note_error(stream, entry->tail, status);
            tu_stream_cancel_entry(entry);
            stream->retired_tail = entry->tail;
            stream->head = (stream->head + 1U) %
                           TU_STREAM_FIFO_CAPACITY;
            --stream->count;
            if (entry->kind == TU_STREAM_ENTRY_FREE &&
                status == TU_UAPI_OK)
                ++tu_retired_frees;
            changed = true;
            if (status != TU_UAPI_OK) {
                tu_stream_cancel_suffix(stream, 0U, status, false);
                break;
            }
        }
    }
    return changed;
}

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
                   entry->kind != TU_STREAM_ENTRY_JOB)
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
                entry->kind != TU_STREAM_ENTRY_JOB))
        return TU_UAPI_EXECUTION;
    status = copy ? tu_copy_job_poll(job) :
             tu_module_job_poll(job);
    if (status == TU_UAPI_NOT_READY)
        return TU_UAPI_OK;
    status = copy ? tu_copy_job_reap(job, &result) :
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

int tu_stream_progress(void)
{
    tu_event_progress();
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
    return TU_UAPI_OK;
}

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
    if (card->active_job || card->sync_job || card->copy_job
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
        if (card->copy_stream == stream)
            keep = 1U;
        stream->closing = true;
        tu_stream_cancel_suffix(stream, keep, TU_UAPI_CANCELLED, true);
    }
    return TU_UAPI_OK;
}

bool tu_stream_owner_quiet(TuTask *owner)
{
    if (!owner)
        return false;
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
    if (!context)
        return TU_UAPI_INVALID;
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
