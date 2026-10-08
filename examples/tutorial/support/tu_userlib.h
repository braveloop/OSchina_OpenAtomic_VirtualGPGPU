#ifndef RVOS_TUTORIAL_USERLIB_H
#define RVOS_TUTORIAL_USERLIB_H

#include "tu_uapi.h"

TuS64 tu_gpu_request(TuU64 operation, void *request, TuU64 bytes);
TuS64 tu_user_yield(void);
_Noreturn void tu_user_exit(int status);

#endif
