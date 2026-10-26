#ifndef RVOS_TUTORIAL_RUNTIME_H
#define RVOS_TUTORIAL_RUNTIME_H

#include "tu_userlib.h"

typedef struct TuRuntimeBuffer {
    TuU64 context;
    TuU64 bo;
    TuU64 resource_epoch;
    TuU64 bytes;
} TuRuntimeBuffer;

_Static_assert(sizeof(TuRuntimeBuffer) == 32 &&
               _Alignof(TuRuntimeBuffer) == 8,
               "private runtime buffer layout");

TuS64 tu_runtime_set_device(TuU32 device);
TuS64 tu_runtime_resolve(TuRuntimeResolve *resolved);
TuS64 tu_runtime_malloc(TuU64 bytes, TuRuntimeBuffer *buffer);
TuS64 tu_runtime_copy(const TuRuntimeBuffer *buffer, TuU64 offset,
                      void *user, TuU64 bytes, TuU32 direction);
TuS64 tu_runtime_free(TuRuntimeBuffer *buffer);
#endif
