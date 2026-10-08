#include "tu_contract.h"

/* S02 first-fit allocator tracks exact allocations; it does not yet create
 * UAPI BO handles, GPUVAs, residency, or device-side page tables. */
static bool tu_power_of_two(u64 value)
{
    return value && !(value & (value - 1U));
}

static u64 tu_align(u64 value, u64 alignment)
{
    return (value + alignment - 1U) & ~(alignment - 1U);
}

int tu_vram_init(TuVram *vram, u64 capacity)
{
    if (!vram || !capacity || (capacity & (TU_VRAM_PAGE_SIZE - 1U)))
        return -1;
    for (u32 i = 0; i < TU_VRAM_EXTENTS; ++i) {
        vram->free_extents[i] = (TuVramExtent){0, 0};
        vram->allocated[i] = (TuVramExtent){0, 0};
    }
    vram->capacity = capacity;
    vram->free_count = 1;
    vram->free_extents[0] = (TuVramExtent){0, capacity};
    return 0;
}

int tu_vram_alloc(TuVram *vram, u64 size, u64 alignment, u64 *offset)
{
    u32 allocation = TU_VRAM_EXTENTS;

    if (!vram || !offset || !size ||
        (size & (TU_VRAM_PAGE_SIZE - 1U)) ||
        alignment < TU_VRAM_PAGE_SIZE || !tu_power_of_two(alignment))
        return -1;
    for (u32 i = 0; i < TU_VRAM_EXTENTS; ++i) {
        if (!vram->allocated[i].size) {
            allocation = i;
            break;
        }
    }
    if (allocation == TU_VRAM_EXTENTS)
        return -1;
    for (u32 i = 0; i < vram->free_count; ++i) {
        TuVramExtent *extent = &vram->free_extents[i];
        u64 begin = extent->offset;
        u64 end = begin + extent->size;
        u64 aligned;
        u64 prefix, suffix;

        if (begin > ~0ULL - (alignment - 1U))
            continue;
        aligned = tu_align(begin, alignment);
        if (aligned > end || size > end - aligned)
            continue;
        prefix = aligned - begin;
        suffix = end - aligned - size;
        if (prefix && suffix && vram->free_count == TU_VRAM_EXTENTS)
            return -1;
        if (prefix && suffix) {
            for (u32 j = vram->free_count; j > i + 1U; --j)
                vram->free_extents[j] = vram->free_extents[j - 1U];
            vram->free_extents[i] = (TuVramExtent){begin, prefix};
            vram->free_extents[i + 1U] =
                (TuVramExtent){aligned + size, suffix};
            ++vram->free_count;
        } else if (prefix) {
            extent->size = prefix;
        } else if (suffix) {
            extent->offset = aligned + size;
            extent->size = suffix;
        } else {
            for (u32 j = i; j + 1U < vram->free_count; ++j)
                vram->free_extents[j] = vram->free_extents[j + 1U];
            --vram->free_count;
        }
        vram->allocated[allocation] = (TuVramExtent){aligned, size};
        *offset = aligned;
        return 0;
    }
    return -1;
}

int tu_vram_free(TuVram *vram, u64 offset, u64 size)
{
    u32 allocation = TU_VRAM_EXTENTS;
    u32 insert = 0;

    if (!vram || !size || (offset & (TU_VRAM_PAGE_SIZE - 1U)) ||
        (size & (TU_VRAM_PAGE_SIZE - 1U)) ||
        offset > vram->capacity || size > vram->capacity - offset)
        return -1;
    for (u32 i = 0; i < TU_VRAM_EXTENTS; ++i) {
        if (vram->allocated[i].size == size &&
            vram->allocated[i].offset == offset) {
            allocation = i;
            break;
        }
    }
    if (allocation == TU_VRAM_EXTENTS ||
        vram->free_count == TU_VRAM_EXTENTS)
        return -1;
    while (insert < vram->free_count &&
           vram->free_extents[insert].offset < offset)
        ++insert;
    for (u32 j = vram->free_count; j > insert; --j)
        vram->free_extents[j] = vram->free_extents[j - 1U];
    vram->free_extents[insert] = (TuVramExtent){offset, size};
    ++vram->free_count;
    vram->allocated[allocation] = (TuVramExtent){0, 0};
    if (insert && vram->free_extents[insert - 1U].offset +
                  vram->free_extents[insert - 1U].size == offset) {
        vram->free_extents[insert - 1U].size += size;
        for (u32 j = insert; j + 1U < vram->free_count; ++j)
            vram->free_extents[j] = vram->free_extents[j + 1U];
        --vram->free_count;
        --insert;
    }
    if (insert + 1U < vram->free_count &&
        vram->free_extents[insert].offset +
        vram->free_extents[insert].size ==
        vram->free_extents[insert + 1U].offset) {
        vram->free_extents[insert].size +=
            vram->free_extents[insert + 1U].size;
        for (u32 j = insert + 1U; j + 1U < vram->free_count; ++j)
            vram->free_extents[j] = vram->free_extents[j + 1U];
        --vram->free_count;
    }
    return 0;
}
