#include "stream.h"
#include "bo.h"

typedef struct TuStreamEntry {
    TuPoolFreeToken free;
    u64 tail;
    bool active;
} TuStreamEntry;

typedef struct TuStream {
    TuContext *context;
    TuTask *owner;
    u64 context_handle;
    u64 resource_epoch;
    u64 accepted_tail;
    u64 retired_tail;
    u32 generation;
    u32 device_generation;
    u32 device;
    u32 owner_slot;
    u32 owner_generation;
    u32 head;
    u32 count;
    int first_error;
    u64 first_error_seq;
    bool active;
    bool closing;
    TuStreamEntry fifo[TU_STREAM_FIFO_CAPACITY];
} TuStream;

static TuStream tu_streams[TU_STREAM_CAPACITY];
static u64 tu_retired_frees;
static u64 tu_exit_cancel_frees;

static u64 tu_stream_handle(const TuStream *stream)
{
    return ((u64)stream->generation << 32) |
           (u32)(stream - tu_streams + 1U);
}

static TuStream *tu_stream_owned(TuTask *owner, u64 handle)
{
    u32 slot = (u32)handle;
    TuStream *stream;

    if (!owner || !slot || slot > TU_STREAM_CAPACITY)
        return NULL;
    stream = &tu_streams[slot - 1U];
    if (!stream->active || stream->generation != (u32)(handle >> 32) ||
        stream->owner_slot != owner->slot ||
        stream->owner_generation != owner->generation)
        return NULL;
    return stream;
}

static int tu_stream_identity(TuStream *stream)
{
    TuRing *ring;

    if (!stream || !stream->active || !stream->context)
        return TU_UAPI_STALE;
    ring = tu_bo_device_ring(stream->device);
    if (!ring ||
        tu_context_validate_identity(stream->owner,
                                      stream->context_handle,
                                      NULL) != TU_UAPI_OK ||
        tu_context_resource_epoch(stream->context) !=
            stream->resource_epoch ||
        ring->generation != stream->device_generation)
        return TU_UAPI_STALE;
    return TU_UAPI_OK;
}

int tu_stream_create(TuTask *owner, u64 context_handle, u64 *handle)
{
    TuContext *context;
    TuStream *stream = NULL;
    TuRing *ring;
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
    ++stream->generation;
    stream->context = context;
    stream->owner = owner;
    stream->context_handle = context_handle;
    stream->resource_epoch = tu_context_resource_epoch(context);
    stream->device_generation = ring->generation;
    stream->device = tu_context_device(context);
    stream->owner_slot = owner->slot;
    stream->owner_generation = owner->generation;
    stream->accepted_tail = 0;
    stream->retired_tail = 0;
    stream->first_error = TU_UAPI_OK;
    stream->first_error_seq = 0;
    stream->head = stream->count = 0;
    stream->closing = false;
    stream->active = true;
    *handle = tu_stream_handle(stream);
    return TU_UAPI_OK;
}

static int tu_stream_prefix(const TuStream *stream, u64 tail)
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

/* No FREE in the suffix has retired: cancel its token but keep its block. */
static void tu_stream_cancel_entries(TuStream *stream, int result,
                                     bool owner_exit)
{
    if (stream->count)
        tu_stream_note_error(stream, stream->fifo[stream->head].tail, result);
    while (stream->count) {
        TuStreamEntry *entry = &stream->fifo[stream->head];

        if (entry->free.active) {
            tu_pool_free_async_cancel(&entry->free);
            if (owner_exit)
                ++tu_exit_cancel_frees;
        }
        stream->retired_tail = entry->tail;
        *entry = (TuStreamEntry){0};
        stream->head = (stream->head + 1U) % TU_STREAM_FIFO_CAPACITY;
        --stream->count;
    }
}

int tu_stream_destroy(TuTask *owner, u64 handle)
{
    TuStream *stream = tu_stream_owned(owner, handle);

    if (!stream)
        return TU_UAPI_STALE;
    if (stream->count)
        return TU_UAPI_BUSY;
    tu_context_put(stream->context);
    stream->context = NULL;
    stream->active = false;
    return TU_UAPI_OK;
}

int tu_stream_pool_free_async(TuTask *owner,
                              const TuPoolFreeAsync *request)
{
    TuStream *stream;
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
    if (stream->count == TU_STREAM_FIFO_CAPACITY)
        return TU_UAPI_BUSY;
    if (stream->accepted_tail == ~(u64)0)
        return TU_UAPI_NO_MEMORY;
    status = tu_pool_free_async_prepare(owner, request->context,
                                        request->pool, request->block,
                                        &token);
    if (status != TU_UAPI_OK)
        return status;
    index = (stream->head + stream->count) % TU_STREAM_FIFO_CAPACITY;
    entry = &stream->fifo[index];
    *entry = (TuStreamEntry){token, ++stream->accepted_tail, true};
    ++stream->count;
    return TU_UAPI_OK;
}

int tu_stream_progress(void)
{
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];

        while (stream->active && stream->count) {
            TuStreamEntry *entry = &stream->fifo[stream->head];
            int status = tu_pool_free_async_poll(&entry->free);

            if (status == TU_UAPI_NOT_READY)
                break;
            tu_stream_note_error(stream, entry->tail, status);
            if (status == TU_UAPI_OK)
                ++tu_retired_frees;
            else if (entry->free.active)
                tu_pool_free_async_cancel(&entry->free);
            stream->retired_tail = entry->tail;
            *entry = (TuStreamEntry){0};
            stream->head = (stream->head + 1U) % TU_STREAM_FIFO_CAPACITY;
            --stream->count;
            if (status != TU_UAPI_OK) {
                tu_stream_cancel_entries(stream, status, false);
                break;
            }
        }
    }
    return TU_UAPI_OK;
}

int tu_stream_query(TuTask *owner, u64 handle)
{
    TuStream *stream = tu_stream_owned(owner, handle);

    if (!stream)
        return TU_UAPI_STALE;
    if (tu_stream_identity(stream) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    return tu_stream_prefix(stream, stream->accepted_tail);
}

int tu_stream_sync(TuTask *owner, u64 handle)
{
    TuStream *stream = tu_stream_owned(owner, handle);
    u64 tail;

    if (!stream)
        return TU_UAPI_STALE;
    if (tu_stream_identity(stream) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    tail = stream->accepted_tail;
    for (u32 i = 0; i < 20000000U; ++i) {
        int status;

        (void)tu_stream_progress();
        status = tu_stream_prefix(stream, tail);
        if (status != TU_UAPI_NOT_READY)
            return status;
    }
    return TU_UAPI_TIMEOUT;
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

bool tu_stream_device_busy(u32 device)
{
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i)
        if (tu_streams[i].active && tu_streams[i].device == device &&
            tu_streams[i].count)
            return true;
    return false;
}

int tu_stream_cancel_queued(TuTask *owner, u64 handle)
{
    TuStream *stream = tu_stream_owned(owner, handle);

    if (!stream)
        return TU_UAPI_STALE;
    if (tu_stream_identity(stream) != TU_UAPI_OK)
        return TU_UAPI_STALE;
    stream->closing = true;
    tu_stream_cancel_entries(stream, TU_UAPI_CANCELLED, false);
    return TU_UAPI_OK;
}

int tu_stream_cancel_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i)
        if (tu_streams[i].active &&
            tu_streams[i].owner_slot == owner->slot &&
            tu_streams[i].owner_generation == owner->generation) {
            tu_streams[i].closing = true;
            tu_stream_cancel_entries(&tu_streams[i], TU_UAPI_CANCELLED, true);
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
    return true;
}

int tu_stream_drop_owner(TuTask *owner)
{
    int status = tu_stream_cancel_owner(owner);

    if (status != TU_UAPI_OK)
        return status;
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i) {
        TuStream *stream = &tu_streams[i];

        if (!stream->active || stream->owner_slot != owner->slot ||
            stream->owner_generation != owner->generation)
            continue;
        tu_context_put(stream->context);
        stream->context = NULL;
        stream->active = false;
    }
    return TU_UAPI_OK;
}

int tu_stream_scope_preflight(TuContext *context)
{
    if (!context)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_STREAM_CAPACITY; ++i)
        if (tu_streams[i].active && tu_streams[i].context == context &&
            tu_streams[i].count)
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

        if (!stream->active || stream->context != context)
            continue;
        tu_context_put(stream->context);
        stream->context = NULL;
        stream->active = false;
    }
    return TU_UAPI_OK;
}

u64 tu_stream_exit_cancel_free_count(void)
{
    return tu_exit_cancel_frees;
}

u64 tu_stream_free_retire_count(void)
{
    return tu_retired_frees;
}
