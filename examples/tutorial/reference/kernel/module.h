#ifndef RVOS_TUTORIAL_MODULE_H
#define RVOS_TUTORIAL_MODULE_H

#include "context.h"

#define TU_MODULE_CAPACITY 16U

int tu_module_load(TuTask *owner, u64 context_handle,
                   const void *image, u32 image_bytes, u32 param_bytes,
                   u32 entry_offset, u64 *module_handle);
int tu_module_unload(TuTask *owner, u64 module_handle);
int tu_module_function_get(TuTask *owner, u64 module_handle,
                            const char name[8], u64 *function_handle);
int tu_module_launch_sync(TuTask *owner, u64 context_handle,
                           u64 function_handle, const void *params,
                           u32 param_bytes, u32 grid, u32 block,
                           u32 shared_bytes);
int tu_module_scope_preflight(TuContext *context);
int tu_module_scope_drop(TuContext *context);
int tu_module_drop_owner(TuTask *owner);
#if TU_HAS_UNIT_38
int tu_module_graph_describe(TuTask *owner, u64 context_handle,
                             u64 function_handle, u32 param_bytes,
                             u32 grid, u32 block, u32 shared_bytes,
                             u64 *code_va);
#if TU_HAS_UNIT_39
typedef struct TuModule TuModule;
int tu_module_graph_acquire(TuTask *owner, u64 context_handle,
                            u64 function_handle, u32 param_bytes,
                            u32 grid, u32 block, u32 shared_bytes,
                            TuModule **token, u64 *code_va);
void tu_module_graph_release(TuModule *token);
#endif
#endif
/* Trusted BO bridge: only the active Module workspace may upload under hold. */
bool tu_module_upload_authorized(TuTask *owner, u64 context_handle,
                                  u64 bo_handle, u32 bytes);
#if TU_HAS_UNIT_30
int tu_module_job_prepare(TuTask *owner, u64 context_handle,
                          u64 function_handle, const void *params,
                          u32 param_bytes, u32 grid, u32 block,
                          u32 shared_bytes, u64 *job_handle, u32 *device);
int tu_module_job_start(u64 job_handle);
int tu_module_job_poll(u64 job_handle);
int tu_module_job_reap(u64 job_handle, int *result);
int tu_module_job_cancel(u64 job_handle);
#endif

#endif
