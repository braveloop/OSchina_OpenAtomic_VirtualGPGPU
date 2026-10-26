#ifndef RVOS_TU_ENGINE_ABI_H
#define RVOS_TU_ENGINE_ABI_H

/* U31 private dual-engine observation window.  This is not public UAPI. */
#define TU_CMD_FLAG_ORDERED                (1U << 28)
#define TU_CMD_FLAG_GRAPH_COPY             (1U << 27)
#define TU_ENGINE_COPY                     0U
#define TU_ENGINE_COMPUTE                  1U
#define TU_ENGINE_TRACE_INVALID            0U
#define TU_ENGINE_TRACE_RUNNING            1U
#define TU_ENGINE_TRACE_DONE               2U
#define TU_ENGINE_TRACE_FAILED             3U
#define TU_REG_ENGINE_BUSY                 0xF0200
#define TU_REG_ENGINE_WINDOW_USED          0xF0204
#define TU_REG_COPY_ACCEPTED_LO            0xF0208
#define TU_REG_COPY_ACCEPTED_HI            0xF020C
#define TU_REG_COPY_DONE_LO                0xF0210
#define TU_REG_COPY_DONE_HI                0xF0214
#define TU_REG_COMPUTE_ACCEPTED_LO         0xF0218
#define TU_REG_COMPUTE_ACCEPTED_HI         0xF021C
#define TU_REG_COMPUTE_DONE_LO             0xF0220
#define TU_REG_COMPUTE_DONE_HI             0xF0224
#define TU_REG_ENGINE_WINDOW_HIGH_WATER    0xF0228
#define TU_REG_ENGINE_OVERLAP_COUNT        0xF022C
#define TU_REG_COPY_TRACE                  0xF0240
#define TU_REG_COMPUTE_TRACE               0xF0280
#define TU_ENGINE_TRACE_BYTES              64U
#define TU_ENGINE_WINDOW_CAPACITY          8U

typedef struct TuEngineTrace {
    unsigned long long stamp;
    unsigned int reset_generation;
    unsigned int engine;
    unsigned long long engine_seq;
    unsigned long long global_seq;
    unsigned long long begin_ns;
    unsigned long long end_ns;
    unsigned int status;
    unsigned char reserved[12];
} TuEngineTrace;

_Static_assert(sizeof(unsigned long long) == 8 &&
               sizeof(unsigned int) == 4 && sizeof(unsigned char) == 1,
               "private engine trace scalars");
_Static_assert(sizeof(TuEngineTrace) == TU_ENGINE_TRACE_BYTES,
               "private engine trace layout");
_Static_assert(__builtin_offsetof(TuEngineTrace, stamp) == 0 &&
               __builtin_offsetof(TuEngineTrace, reset_generation) == 8 &&
               __builtin_offsetof(TuEngineTrace, engine) == 12 &&
               __builtin_offsetof(TuEngineTrace, engine_seq) == 16 &&
               __builtin_offsetof(TuEngineTrace, global_seq) == 24 &&
               __builtin_offsetof(TuEngineTrace, begin_ns) == 32 &&
               __builtin_offsetof(TuEngineTrace, end_ns) == 40 &&
               __builtin_offsetof(TuEngineTrace, status) == 48 &&
               __builtin_offsetof(TuEngineTrace, reserved) == 52,
               "private engine trace offsets");

#endif
