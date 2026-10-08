#ifndef TU_FAST_H
#define TU_FAST_H

#include "tu_vm.h"
#include "../../../shared/gpgpu_abi.h"

/* U54 exercise: return -1 for ordinary RV32, 0 for a Fast fault,
 * and 1 only after a bounded, permission-checked Fast operation. */
int tu_fast_execute(TuVmRun *vm, const GPGPUCommand *command,
                    const uint32_t *generation, uint32_t admitted);

#endif
