#ifndef RVOS_TUTORIAL_STREAM_H
#define RVOS_TUTORIAL_STREAM_H

#include "context.h"

#define TU_STREAM_CAPACITY 8U
#define TU_STREAM_FIFO_CAPACITY 4U

#if TU_HAS_UNIT_31
typedef struct TuStream TuStream;
typedef struct TuEventSnapshot TuEventSnapshot;
typedef struct TuStreamPrefix {
    TuStream *source;
    TuTask *owner;
    TuContext *context;
    u64 context_handle;
    u64 tail;
    u64 resource_epoch;
    u64 device_generation;
    u32 owner_slot;
    u32 owner_generation;
    int result;
    bool terminal;
} TuStreamPrefix;

int tu_stream_prefix_capture(TuTask *owner, u64 stream,
                             TuContext *expected, TuStreamPrefix *prefix);
int tu_stream_prefix_poll(TuStreamPrefix *prefix);
void tu_stream_prefix_put(TuStreamPrefix *prefix);
int tu_stream_wait_event(TuTask *owner, u64 stream,
                          TuContext *expected, TuEventSnapshot *snapshot);
#endif

int tu_stream_create(TuTask *owner, u64 context_handle, u64 *handle);
int tu_stream_destroy(TuTask *owner, u64 handle);
int tu_stream_query(TuTask *owner, u64 handle);
int tu_stream_sync(TuTask *owner, u64 handle);
#if TU_HAS_UNIT_30
int tu_stream_launch_async(TuTask *owner, u64 context_handle, u64 stream,
                            u64 function, const void *params,
                            u32 param_bytes, u32 grid, u32 block,
                            u32 shared_bytes);
int tu_stream_launch_sync(TuTask *owner, u64 context_handle,
                           u64 function, const void *params,
                           u32 param_bytes, u32 grid, u32 block,
                           u32 shared_bytes);
#endif
int tu_stream_progress(void);
int tu_stream_wait_result(TuTask *owner, u64 handle, u64 tail);
bool tu_stream_device_busy(u32 device);
int tu_stream_cancel_owner(TuTask *owner);
bool tu_stream_owner_quiet(TuTask *owner);
int tu_stream_drop_owner(TuTask *owner);
int tu_stream_scope_preflight(TuContext *context);
int tu_stream_scope_drop(TuContext *context);
#if TU_HAS_UNIT_40
int tu_stream_graph_launch_async(TuTask *owner, u64 exec, u64 stream);
#endif
#if TU_HAS_UNIT_38
int tu_stream_capture_check(TuTask *owner, u64 handle,
                            TuContext *expected);
#endif
#if TU_HAS_UNIT_32 || TU_HAS_UNIT_18
int tu_stream_cancel_queued(TuTask *owner, u64 handle);
#endif
#if TU_HAS_UNIT_32
u64 tu_stream_exit_cancel_job_count(void);
u64 tu_stream_exit_cancel_wait_count(void);
#if TU_HAS_UNIT_60
u64 tu_stream_exit_cancel_graph_count(void);
#endif
#endif
#if TU_HAS_UNIT_33
int tu_stream_copy_async(TuTask *owner, const TuCopyAsync *request);
#if TU_HAS_UNIT_34
int tu_stream_copy_2d_async(TuTask *owner, const TuCopy2DAsync *request);
#endif
#if TU_HAS_UNIT_35
int tu_stream_copy_d2d_async(TuTask *owner, const TuCopyD2DAsync *request);
#endif
#endif
#if TU_HAS_UNIT_18
int tu_stream_pool_free_async(TuTask *owner,
                               const TuPoolFreeAsync *request);
u64 tu_stream_exit_cancel_free_count(void);
u64 tu_stream_free_retire_count(void);
#endif

#endif
