#ifndef TU_MEMORY_H
#define TU_MEMORY_H

#include <stdbool.h>
#include <stdint.h>
#include "qemu/thread.h"

#define TU_MEMORY_STRIPES 64U

typedef struct TuMemory {
    uint8_t *vram;
    uint64_t size;
    QemuMutex stripe[TU_MEMORY_STRIPES];
} TuMemory;

void tu_memory_init(TuMemory *memory, uint8_t *vram, uint64_t size);
void tu_memory_destroy(TuMemory *memory);
bool tu_memory_read(TuMemory *memory, uint64_t at, void *out, uint32_t bytes);
bool tu_memory_write(TuMemory *memory, uint64_t at, const void *source,
                     uint32_t bytes);
bool tu_memory_copy(TuMemory *memory, uint64_t source, uint64_t destination,
                    uint32_t bytes);
bool tu_memory_load32(TuMemory *memory, uint64_t at, uint32_t *value);
bool tu_memory_load64(TuMemory *memory, uint64_t at, uint64_t *value);
bool tu_memory_store32(TuMemory *memory, uint64_t at, uint32_t value);

#endif
