#ifndef TU_FAST_H
#define TU_FAST_H

#include "tu_vm.h"
#include "../../../shared/gpgpu_abi.h"

/* -1: ordinary RV32 image; 0: recognized Fast image failed; 1: completed. */
int tu_fast_execute(TuVmRun *vm, const GPGPUCommand *command,
                    const uint32_t *generation, uint32_t admitted);

#endif
