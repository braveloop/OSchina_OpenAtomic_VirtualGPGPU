#include "qemu/osdep.h"
#include "tu_memory.h"

/* A fragment spans at most two 4 KiB pages.  Copy can touch two source
 * and two destination pages, so a sorted four-stripe set is sufficient. */
static bool tu_memory_valid(TuMemory *memory, uint64_t at, uint32_t bytes)
{
    return memory && memory->vram && bytes && bytes <= 4096U &&
           at <= memory->size && bytes <= memory->size - at;
}

static void tu_memory_insert(uint32_t keys[4], uint32_t *used,
                             uint64_t page)
{
    uint32_t key = (uint32_t)(page % TU_MEMORY_STRIPES);
    uint32_t i = 0;

    while (i < *used && keys[i] < key)
        ++i;
    if (i < *used && keys[i] == key)
        return;
    for (uint32_t j = *used; j > i; --j)
        keys[j] = keys[j - 1U];
    keys[i] = key;
    ++*used;
}

static void tu_memory_collect(uint32_t keys[4], uint32_t *used,
                              uint64_t at, uint32_t bytes)
{
    tu_memory_insert(keys, used, at >> 12);
    if ((at >> 12) != ((at + bytes - 1U) >> 12))
        tu_memory_insert(keys, used, (at + bytes - 1U) >> 12);
}

static void tu_memory_acquire(TuMemory *memory, const uint32_t keys[4],
                              uint32_t used)
{
    for (uint32_t i = 0; i < used; ++i)
        qemu_mutex_lock(&memory->stripe[keys[i]]);
}

static void tu_memory_release(TuMemory *memory, const uint32_t keys[4],
                              uint32_t used)
{
    while (used)
        qemu_mutex_unlock(&memory->stripe[keys[--used]]);
}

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
    uint32_t keys[4], used = 0;

    if (!out || !tu_memory_valid(memory, at, bytes))
        return false;
    tu_memory_collect(keys, &used, at, bytes);
    tu_memory_acquire(memory, keys, used);
    memcpy(out, memory->vram + at, bytes);
    tu_memory_release(memory, keys, used);
    return true;
}

bool tu_memory_write(TuMemory *memory, uint64_t at, const void *source,
                     uint32_t bytes)
{
    uint32_t keys[4], used = 0;

    if (!source || !tu_memory_valid(memory, at, bytes))
        return false;
    tu_memory_collect(keys, &used, at, bytes);
    tu_memory_acquire(memory, keys, used);
    memcpy(memory->vram + at, source, bytes);
    tu_memory_release(memory, keys, used);
    return true;
}

bool tu_memory_copy(TuMemory *memory, uint64_t source, uint64_t destination,
                    uint32_t bytes)
{
    uint32_t keys[4], used = 0;

    if (!tu_memory_valid(memory, source, bytes) ||
        !tu_memory_valid(memory, destination, bytes))
        return false;
    tu_memory_collect(keys, &used, source, bytes);
    tu_memory_collect(keys, &used, destination, bytes);
    tu_memory_acquire(memory, keys, used);
    memmove(memory->vram + destination, memory->vram + source, bytes);
    tu_memory_release(memory, keys, used);
    return true;
}

bool tu_memory_load32(TuMemory *memory, uint64_t at, uint32_t *value)
{
    uint8_t bytes[4];

    if (!value || !tu_memory_read(memory, at, bytes, sizeof(bytes)))
        return false;
    *value = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
             ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
    return true;
}

bool tu_memory_load64(TuMemory *memory, uint64_t at, uint64_t *value)
{
    uint8_t bytes[8];
    uint64_t result = 0;

    if (!value || !tu_memory_read(memory, at, bytes, sizeof(bytes)))
        return false;
    for (uint32_t i = 0; i < sizeof(bytes); ++i)
        result |= (uint64_t)bytes[i] << (i * 8U);
    *value = result;
    return true;
}

bool tu_memory_store32(TuMemory *memory, uint64_t at, uint32_t value)
{
    uint8_t bytes[4] = {(uint8_t)value, (uint8_t)(value >> 8),
                        (uint8_t)(value >> 16), (uint8_t)(value >> 24)};

    return tu_memory_write(memory, at, bytes, sizeof(bytes));
}
