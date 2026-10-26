#include "stream.h"

#if TU_UNIT >= 18
int tu_stream_cancel_queued(TuTask *owner, u64 handle)
{
    (void)owner; (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif

#if TU_UNIT >= 32
u64 tu_stream_exit_cancel_job_count(void)
{
    return 0; /* TODO: count only actual Task-exit queued Job releases. */
}

u64 tu_stream_exit_cancel_wait_count(void)
{
    return 0; /* TODO: count only actual Task-exit WAIT snapshot puts. */
}
#if TU_UNIT >= 60
u64 tu_stream_exit_cancel_graph_count(void)
{
    return 0; /* TODO: count only actual Task-exit queued Graph releases. */
}
#endif
#endif

#if TU_UNIT >= 31
int tu_stream_prefix_capture(TuTask *owner, u64 stream,
                             TuContext *expected, TuStreamPrefix *prefix)
{
    (void)owner; (void)stream; (void)expected; (void)prefix;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_stream_prefix_poll(TuStreamPrefix *prefix)
{
    (void)prefix;
    return TU_UAPI_NOT_SUPPORTED;
}

void tu_stream_prefix_put(TuStreamPrefix *prefix)
{
    (void)prefix;
}

int tu_stream_wait_event(TuTask *owner, u64 stream,
                          TuContext *expected, TuEventSnapshot *snapshot)
{
    (void)owner; (void)stream; (void)expected; (void)snapshot;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif

/* Independent learner skeleton: U18 introduces FREE/cancel; U30 adds Jobs. */
int tu_stream_create(TuTask *owner, u64 context_handle, u64 *handle)
{
    (void)owner;
    (void)context_handle;
    (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_stream_destroy(TuTask *owner, u64 handle)
{
    (void)owner;
    (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_stream_query(TuTask *owner, u64 handle)
{
    (void)owner;
    (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_stream_sync(TuTask *owner, u64 handle)
{
    (void)owner;
    (void)handle;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_stream_launch_async(TuTask *owner, u64 context_handle, u64 stream,
                            u64 function, const void *params,
                            u32 param_bytes, u32 grid, u32 block,
                            u32 shared_bytes)
{
    (void)owner;
    (void)context_handle;
    (void)stream;
    (void)function;
    (void)params;
    (void)param_bytes;
    (void)grid;
    (void)block;
    (void)shared_bytes;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_stream_progress(void)
{
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_stream_launch_sync(TuTask *owner, u64 context_handle,
                           u64 function, const void *params,
                           u32 param_bytes, u32 grid, u32 block,
                           u32 shared_bytes)
{
    (void)owner; (void)context_handle; (void)function; (void)params;
    (void)param_bytes; (void)grid; (void)block; (void)shared_bytes;
    return TU_UAPI_NOT_SUPPORTED;
}

#if TU_UNIT >= 33
int tu_stream_copy_async(TuTask *owner, const TuCopyAsync *request)
{
    (void)owner; (void)request;
    return TU_UAPI_NOT_SUPPORTED;
}

#if TU_UNIT >= 34
int tu_stream_copy_2d_async(TuTask *owner, const TuCopy2DAsync *request)
{
    (void)owner; (void)request;
    return TU_UAPI_NOT_SUPPORTED;
}
#endif
#if TU_UNIT >= 35
int tu_stream_copy_d2d_async(TuTask *owner, const TuCopyD2DAsync *request)
{
    (void)owner; (void)request;
    return TU_UAPI_NOT_SUPPORTED; /* U35: reuse the accepted COPY FIFO. */
}
#endif
#endif

#if TU_UNIT >= 18
int tu_stream_pool_free_async(TuTask *owner,
                               const TuPoolFreeAsync *request)
{
    (void)owner; (void)request;
    return TU_UAPI_NOT_SUPPORTED;
}

u64 tu_stream_exit_cancel_free_count(void)
{
    return 0; /* TODO: count only actual Task-exit queued FREE cancellations. */
}

u64 tu_stream_free_retire_count(void)
{
    return 0; /* TODO: count only successfully retired FREE controls. */
}
#endif

int tu_stream_wait_result(TuTask *owner, u64 handle, u64 tail)
{
    (void)owner; (void)handle; (void)tail;
    return TU_UAPI_NOT_SUPPORTED;
}

bool tu_stream_device_busy(u32 device)
{
    (void)device;
    return false;
}

int tu_stream_cancel_owner(TuTask *owner)
{
    (void)owner;
    return TU_UAPI_NOT_SUPPORTED;
}

bool tu_stream_owner_quiet(TuTask *owner)
{
    (void)owner;
    return false;
}

int tu_stream_drop_owner(TuTask *owner)
{
    (void)owner;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_stream_scope_preflight(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}

int tu_stream_scope_drop(TuContext *context)
{
    (void)context;
    return TU_UAPI_NOT_SUPPORTED;
}
