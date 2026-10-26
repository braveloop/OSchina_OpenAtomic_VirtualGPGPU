#ifndef RVOS_TUTORIAL_PIN_H
#define RVOS_TUTORIAL_PIN_H

#include "task.h"

#define TU_PIN_CAPACITY 16U
#define TU_PIN_PAGE_LIMIT 32U

typedef struct TuHostPin TuHostPin;

int tu_pin_register(TuTask *owner, u64 user_va, u64 bytes,
                    u32 access, u64 *handle);
int tu_pin_unregister(TuTask *owner, u64 handle);
int tu_pin_acquire(TuTask *owner, u64 handle, u64 offset, u64 bytes,
                   u32 required_access, TuHostPin **out);
void tu_pin_put(TuHostPin *pin);
int tu_pin_segment(TuHostPin *pin, u64 offset, u64 remaining,
                   u64 *gpa, u32 *chunk);
int tu_pin_drop_owner(TuTask *owner);

#endif
