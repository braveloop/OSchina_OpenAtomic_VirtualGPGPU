#ifndef RVOS_TUTORIAL_TRACE_H
#define RVOS_TUTORIAL_TRACE_H

#include "tu_contract.h"
#include "tu_engine_abi.h"
#include "../../../shared/gpgpu_trace.h"

/* The private teaching device numbers Copy=0/Compute=1.  The production
 * ABI numbers Compute=0/Copy=1; conversion belongs at this one boundary. */
static inline u32 tu_trace_engine_id(u32 private_engine)
{
    return private_engine == TU_ENGINE_COPY ? GPGPU_ENGINE_COPY :
           private_engine == TU_ENGINE_COMPUTE ? GPGPU_ENGINE_COMPUTE : ~0U;
}

_Static_assert(sizeof(GPGPUTraceRecord) == GPGPU_TRACE_RECORD_SIZE,
               "shared timeline record layout");

#endif
