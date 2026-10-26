#ifndef RVOS_TUTORIAL_GRAPH_H
#define RVOS_TUTORIAL_GRAPH_H

#include "context.h"

#define TU_GRAPH_NODE_LIMIT 256U
#define TU_GRAPH_DEP_WORDS 4U
#define TU_GRAPH_PARAM_LIMIT 65536U

int tu_graph_begin(TuTask *owner, u64 context, u64 stream);
int tu_graph_end(TuTask *owner, u64 stream, u64 *handle);
int tu_graph_destroy(TuTask *owner, u64 handle);
int tu_graph_instantiate(TuTask *owner, u64 graph, u64 *exec);
int tu_graph_launch(TuTask *owner, u64 exec, u64 stream);
int tu_graph_exec_update(TuTask *owner, u64 exec, u64 graph);
int tu_graph_exec_destroy(TuTask *owner, u64 exec);
#if TU_HAS_UNIT_40
int tu_graph_job_prepare(TuTask *owner, u64 exec, u64 *job, u32 *device);
int tu_graph_job_start(u64 job);
int tu_graph_job_poll(u64 job);
int tu_graph_job_reap(u64 job, int *result);
int tu_graph_job_cancel(u64 job);
bool tu_graph_job_context_matches(u64 job, TuContext *context);
#endif

bool tu_graph_capturing(TuTask *owner);
int tu_graph_invalidate(TuTask *owner, int result);
int tu_graph_capture_kernel(TuTask *owner, u64 context, u64 stream,
                            u64 function, const void *params,
                            u32 param_bytes, u32 grid, u32 block,
                            u32 shared_bytes);
int tu_graph_capture_copy(TuTask *owner, const TuCopyAsync *copy);
int tu_graph_capture_event_record(TuTask *owner, u64 event, u64 stream);
int tu_graph_capture_event_wait(TuTask *owner, u64 event, u64 stream);
int tu_graph_drop_owner(TuTask *owner);
int tu_graph_scope_preflight(TuContext *context);
int tu_graph_scope_drop(TuContext *context);
#if TU_HAS_UNIT_39
/* Fixed KMD test only: inject a malformed edge before trust-boundary checks. */
int tu_graph_test_set_edge(TuTask *owner, u64 graph, u32 node, u32 dep);
#endif

#endif
