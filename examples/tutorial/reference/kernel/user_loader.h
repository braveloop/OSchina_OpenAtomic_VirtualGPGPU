#ifndef RVOS_TUTORIAL_USER_LOADER_H
#define RVOS_TUTORIAL_USER_LOADER_H

#include "task.h"

/* Load the complete embedded RV64 ELF into pages owned by this Task. */
int tu_user_load_elf(TuTask *task, const u8 *image, size_t bytes);

#endif
