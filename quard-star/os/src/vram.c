#include <timeros/os.h>
#include <timeros/vram.h>

typedef struct {
    u64 next;
    u64 end;
} VramArena;

static VramArena control_arena;
static VramArena device_arena;

#define VRAM_FREE_EXTENTS 64
typedef struct {
    u64 offset;
    u64 size;
} VramExtent;

static VramExtent free_extents[VRAM_FREE_EXTENTS];
static u32 free_extent_count;
static u64 device_start;

static u64 align_up_u64(u64 value, u64 alignment)
{
    if (!alignment || (alignment & (alignment - 1)) ||
        value > ~(u64)0 - (alignment - 1)) {
        return VRAM_ALLOC_FAIL;
    }
    return (value + alignment - 1) & ~(alignment - 1);
}

static u64 arena_alloc(VramArena *arena, u64 size, u64 alignment)
{
    if (!size) {
        return VRAM_ALLOC_FAIL;
    }

    u64 offset = align_up_u64(arena->next, alignment);
    if (offset == VRAM_ALLOC_FAIL || offset > arena->end ||
        size > arena->end - offset) {
        return VRAM_ALLOC_FAIL;
    }

    arena->next = offset + size;
    return offset;
}

int vram_init(u64 vram_size, u64 zone_b_start)
{
    zone_b_start = align_up_u64(zone_b_start, VRAM_DEV_ALIGN);
    if (zone_b_start == VRAM_ALLOC_FAIL || vram_size < VRAM_CTRL_SIZE ||
        zone_b_start < VRAM_CTRL_SIZE || zone_b_start > vram_size) {
        return -1;
    }

    /* 0..2 MiB is the fixed bootstrap aperture used by early bring-up
     * kernels and selftests.  Page tables and all dynamic KMD metadata start
     * above it so guest uploads can never overwrite live PDE/PTE pages. */
    control_arena.next = 2ULL * 1024 * 1024;
    control_arena.end = VRAM_CTRL_SIZE;
    device_arena.next = zone_b_start;
    device_arena.end = vram_size;
    device_start = zone_b_start;
    free_extent_count = 0;
    return 0;
}

u64 vram_alloc_ctrl(size_t size)
{
    return arena_alloc(&control_arena, size, 16);
}

u64 vram_alloc_ctrl_aligned(size_t size, u64 alignment)
{
    return arena_alloc(&control_arena, size, alignment);
}

u64 vram_alloc(size_t size)
{
    u64 rounded = align_up_u64(size, VRAM_DEV_ALIGN);

    if (rounded == VRAM_ALLOC_FAIL) {
        return VRAM_ALLOC_FAIL;
    }
    for (u32 index = 0; index < free_extent_count; index++) {
        if (free_extents[index].size >= rounded) {
            u64 offset = free_extents[index].offset;

            free_extents[index].offset += rounded;
            free_extents[index].size -= rounded;
            if (!free_extents[index].size) {
                free_extents[index] =
                    free_extents[--free_extent_count];
            }
            return offset;
        }
    }
    return arena_alloc(&device_arena, rounded, VRAM_DEV_ALIGN);
}

int vram_free(u64 offset, size_t size)
{
    u64 rounded = align_up_u64(size, VRAM_DEV_ALIGN);

    if ((offset & (VRAM_DEV_ALIGN - 1)) || !size ||
        rounded == VRAM_ALLOC_FAIL || offset < device_start ||
        offset > device_arena.next || rounded > device_arena.next - offset) {
        return -1;
    }
    for (u32 index = 0; index < free_extent_count; index++) {
        u64 begin = free_extents[index].offset;
        u64 end = begin + free_extents[index].size;

        if (offset < end && begin < offset + rounded) {
            return -1;
        }
    }
    if (free_extent_count == VRAM_FREE_EXTENTS) {
        return -1;
    }
    free_extents[free_extent_count++] = (VramExtent) {
        .offset = offset,
        .size = rounded,
    };

    /* The table is intentionally small; repeated merging keeps metadata
     * bounded and makes cudaFree-like reuse deterministic. */
    for (u32 left = 0; left < free_extent_count; left++) {
        for (u32 right = left + 1; right < free_extent_count; right++) {
            u64 left_end = free_extents[left].offset +
                           free_extents[left].size;
            u64 right_end = free_extents[right].offset +
                            free_extents[right].size;

            if (left_end == free_extents[right].offset) {
                free_extents[left].size += free_extents[right].size;
            } else if (right_end == free_extents[left].offset) {
                free_extents[left].offset = free_extents[right].offset;
                free_extents[left].size += free_extents[right].size;
            } else {
                continue;
            }
            free_extents[right] = free_extents[--free_extent_count];
            right = left;
        }
    }
    return 0;
}

void vram_selftest(void)
{
    u64 control_a = vram_alloc_ctrl(1);
    u64 control_b = vram_alloc_ctrl(17);
    u64 device_a = vram_alloc(1);
    u64 device_b;

    if (control_a == VRAM_ALLOC_FAIL || control_b == VRAM_ALLOC_FAIL ||
        device_a == VRAM_ALLOC_FAIL || (control_a & 15) ||
        (control_b & 15) || (device_a & (VRAM_DEV_ALIGN - 1))) {
        panic("VRAM arena selftest failed");
    }
    if (vram_free(device_a, 1) != 0 ||
        (device_b = vram_alloc(1)) != device_a) {
        panic("VRAM free/reuse selftest failed");
    }

    printk("VRAM ARENA PASS ctrl=%lx,%lx dev=%lx reuse=%lx\n",
           control_a, control_b, device_a, device_b);
}
