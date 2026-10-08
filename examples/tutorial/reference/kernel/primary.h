#ifndef RVOS_TUTORIAL_PRIMARY_H
#define RVOS_TUTORIAL_PRIMARY_H

#include "context.h"

typedef struct TuPrimaryUndo {
    u64 handle;
    u64 previous_top;
    u32 device;
    u32 previous_retain_count;
    u32 previous_depth;
    u32 previous_selected;
    bool previous_runtime_owned;
    bool previous_active;
    bool created;
    bool changed;
} TuPrimaryUndo;

int tu_primary_retain(TuTask *owner, u32 device, u64 *handle,
                      TuPrimaryUndo *undo);
int tu_primary_release(TuTask *owner, u32 device);
int tu_primary_reset(TuTask *owner, u32 device);
int tu_primary_state(TuTask *owner, u32 device, u32 *active,
                      u32 *retain_count, u64 *handle, u64 *resource_epoch);
int tu_primary_set_device(TuTask *owner, u32 device);
int tu_primary_runtime_resolve(TuTask *owner, u32 *device, u64 *context,
                                u64 *resource_epoch, TuPrimaryUndo *undo);
void tu_primary_rollback(TuTask *owner, const TuPrimaryUndo *undo);
void tu_primary_drop_owner(TuTask *owner);

#endif
