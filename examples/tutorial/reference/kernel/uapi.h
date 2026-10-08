#ifndef RVOS_TUTORIAL_UAPI_DISPATCH_H
#define RVOS_TUTORIAL_UAPI_DISPATCH_H

#include "task.h"

TuS64 tu_uapi_dispatch(TuTask *task, u64 operation, u64 request,
                       u64 bytes);

#endif
