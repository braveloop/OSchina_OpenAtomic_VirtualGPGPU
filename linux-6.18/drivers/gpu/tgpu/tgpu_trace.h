/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM tgpu
#if !defined(TGPU_TRACE_H) || defined(TRACE_HEADER_MULTI_READ)
#define TGPU_TRACE_H
#include <linux/tracepoint.h>

TRACE_EVENT(tgpu_job,
    TP_PROTO(const char *stage, unsigned int bdf, u32 generation, u32 ctx,
             u32 stream, u64 ticket, u32 engine, u64 seq, int status),
    TP_ARGS(stage, bdf, generation, ctx, stream, ticket, engine, seq, status),
    TP_STRUCT__entry(
        __string(stage, stage)
        __field(u32, bdf) __field(u32, generation) __field(u32, ctx)
        __field(u32, stream) __field(u64, ticket) __field(u32, engine)
        __field(u64, seq) __field(int, status)
    ),
    TP_fast_assign(
        __assign_str(stage);
        __entry->bdf = bdf; __entry->generation = generation; __entry->ctx = ctx;
        __entry->stream = stream; __entry->ticket = ticket;
        __entry->engine = engine; __entry->seq = seq; __entry->status = status;
    ),
    TP_printk("%s bdf=%04x gen=%u ctx=%u stream=%u ticket=%llu engine=%u seq=%llu status=%d",
        __get_str(stage), __entry->bdf, __entry->generation, __entry->ctx,
        __entry->stream, __entry->ticket, __entry->engine, __entry->seq, __entry->status)
);
#endif
#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE tgpu_trace
#include <trace/define_trace.h>
