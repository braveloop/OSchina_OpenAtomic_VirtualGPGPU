#include "qemu/osdep.h"
#include "tu_fast.h"

int tu_fast_execute(TuVmRun *vm, const GPGPUCommand *command,
                    const uint32_t *generation, uint32_t admitted)
{
    (void)vm;
    (void)command;
    (void)generation;
    (void)admitted;
    /* TODO: implement private Fast tag, VM spans and bounded FP32 loops. */
    return -1;
}
