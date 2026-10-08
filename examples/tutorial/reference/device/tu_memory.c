#include "qemu/osdep.h"
#include "tu_memory.h"

/* A 4 KiB physical page owns one stripe.  A command fragment touches at
 * most two pages at either end, so four sorted unique locks suffice. */
static bool tu_memory_span(TuMemory *memory, uint64_t at, uint32_t bytes)
{
    return memory && memory->vram && bytes && bytes <= 4096U &&
           at <= memory->size && bytes <= memory->size - at;
}

static void tu_memory_add(uint32_t stripes[4], uint32_t *count, uint64_t page)
{
    uint32_t stripe = (uint32_t)(page % TU_MEMORY_STRIPES);
    uint32_t place = 0;

    while (place < *count && stripes[place] < stripe)
        ++place;
    if (place < *count && stripes[place] == stripe)
        return;
    memmove(&stripes[place + 1], &stripes[place],
            (*count - place) * sizeof(stripes[0]));
    stripes[place] = stripe;
    ++*count;
}

static void tu_memory_pages(uint32_t stripes[4], uint32_t *count,
                            uint64_t at, uint32_t bytes)
{
    tu_memory_add(stripes, count, at >> 12);
    if ((at >> 12) != ((at + bytes - 1U) >> 12))
        tu_memory_add(stripes, count, (at + bytes - 1U) >> 12);
}

static void tu_memory_lock(TuMemory *memory, const uint32_t stripes[4],
                           uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i)
        qemu_mutex_lock(&memory->stripe[stripes[i]]);
}

static void tu_memory_unlock(TuMemory *memory, const uint32_t stripes[4],
                             uint32_t count)
{
    while (count)
        qemu_mutex_unlock(&memory->stripe[stripes[--count]]);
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
    uint32_t stripes[4], count = 0;

    if (!out || !tu_memory_span(memory, at, bytes))
        return false;
    tu_memory_pages(stripes, &count, at, bytes);
    tu_memory_lock(memory, stripes, count);
    memcpy(out, memory->vram + at, bytes);
    tu_memory_unlock(memory, stripes, count);
    return true;
}

bool tu_memory_write(TuMemory *memory, uint64_t at, const void *source,
                     uint32_t bytes)
{
    uint32_t stripes[4], count = 0;

    if (!source || !tu_memory_span(memory, at, bytes))
        return false;
    tu_memory_pages(stripes, &count, at, bytes);
    tu_memory_lock(memory, stripes, count);
    memcpy(memory->vram + at, source, bytes);
    tu_memory_unlock(memory, stripes, count);
    return true;
}

bool tu_memory_copy(TuMemory *memory, uint64_t source, uint64_t destination,
                    uint32_t bytes)
{
    uint32_t stripes[4], count = 0;

    if (!tu_memory_span(memory, source, bytes) ||
        !tu_memory_span(memory, destination, bytes))
        return false;
    tu_memory_pages(stripes, &count, source, bytes);
    tu_memory_pages(stripes, &count, destination, bytes);
    tu_memory_lock(memory, stripes, count);
    memmove(memory->vram + destination, memory->vram + source, bytes);
    tu_memory_unlock(memory, stripes, count);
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
