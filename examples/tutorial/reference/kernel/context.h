#ifndef RVOS_TUTORIAL_CONTEXT_H
#define RVOS_TUTORIAL_CONTEXT_H

#include "task.h"

#define TU_CONTEXT_CAPACITY 32U

typedef struct TuContext TuContext;

int tu_context_create(TuTask *owner, u32 device, u64 *handle);
int tu_context_destroy(TuTask *owner, u64 handle);
int tu_context_info(TuTask *owner, u64 handle, u32 *device,
                    u64 *device_generation);
void tu_context_rollback(TuTask *owner, u64 handle);
void tu_context_drop_owner(TuTask *owner);
#if TU_UNIT >= 12
int tu_context_resolve(TuTask *owner, u64 handle, TuContext **out);
int tu_context_acquire(TuTask *owner, u64 handle, TuContext **out);
void tu_context_put(TuContext *context);
u32 tu_context_device(const TuContext *context);
#if TU_UNIT >= 19
/* Identity is usable by GET/POP even when primary resources are inactive. */
int tu_context_validate_identity(TuTask *owner, u64 handle,
                                 TuContext **out);
int tu_context_create_primary(TuTask *owner, u32 device, u64 *handle);
bool tu_context_is_primary(const TuContext *context);
bool tu_context_resources_active(const TuContext *context);
bool tu_context_primary_poisoned(const TuContext *context);
u64 tu_context_resource_epoch(const TuContext *context);
int tu_context_primary_deactivate(TuContext *context);
int tu_context_primary_activate(TuContext *context);
void tu_context_primary_restore_active(TuContext *context, bool active);
void tu_context_primary_poison(TuContext *context);
#endif
#if TU_UNIT >= 14
u32 tu_context_slot(const TuContext *context);
#endif
#endif

#endif
