#ifndef RVOS_TUTORIAL_USER_LOADER_H
#define RVOS_TUTORIAL_USER_LOADER_H

#include "task.h"

int tu_user_load_elf(TuTask *task, const u8 *image, size_t bytes);

#endif
