#include "qemu/osdep.h"
#include "tu_memory.h"

/* TODO U19: hash physical 4 KiB pages to sorted, unique stripes for Managed
 * memory; U36 dual-engine execution reuses this protection.  The development
 * endpoint cannot claim concurrent PTE, RV32, DMA or D2D access until then. */
void tu_memory_init(TuMemory *memory, uint8_t *vram, uint64_t size)
{
    memory->vram = vram;
    memory->size = size;
    for (uint32_t i = 0; i < TU_MEMORY_STRIPES; ++i)
        qemu_mutex_init(&memory->stripe[i]);
}

void tu_memory_destroy(TuMemory *memory)
{
    for (uint32_t i = 0; i < TU_MEMORY_STRIPES; ++i)
        qemu_mutex_destroy(&memory->stripe[i]);
}

bool tu_memory_read(TuMemory *memory, uint64_t at, void *out, uint32_t bytes)
{
    (void)memory; (void)at; (void)out; (void)bytes;
    return false;
}

bool tu_memory_write(TuMemory *memory, uint64_t at, const void *source,
                     uint32_t bytes)
{
    (void)memory; (void)at; (void)source; (void)bytes;
    return false;
}

bool tu_memory_copy(TuMemory *memory, uint64_t source, uint64_t destination,
                    uint32_t bytes)
{
    (void)memory; (void)source; (void)destination; (void)bytes;
    return false;
}

bool tu_memory_load32(TuMemory *memory, uint64_t at, uint32_t *value)
{
    (void)memory; (void)at; (void)value;
    return false;
}

bool tu_memory_load64(TuMemory *memory, uint64_t at, uint64_t *value)
{
    (void)memory; (void)at; (void)value;
    return false;
}

bool tu_memory_store32(TuMemory *memory, uint64_t at, uint32_t value)
{
    (void)memory; (void)at; (void)value;
    return false;
}
