#include <rvos/os.h>
#include <rvos/vram.h>
#include <rvos/gpgpu.h>
#include <rvos/spinlock.h>

typedef struct {
    u64 next;
    u64 end;
} VramArena;

#define VRAM_FREE_EXTENTS 512
#define VRAM_CTRL_FREE_EXTENTS 4096
typedef struct {
    u64 offset;
    u64 size;
} VramExtent;

typedef struct {
    VramArena control_arena;
    VramArena device_arena;
    VramExtent free_extents[VRAM_FREE_EXTENTS];
    VramExtent control_free_extents[VRAM_CTRL_FREE_EXTENTS];
    u32 free_extent_count;
    u32 control_free_extent_count;
    u64 device_start;
    u64 device_live_bytes;
    u64 control_live_bytes;
    RvosSpinLock lock;
} VramState;

static VramState states[GPU_MAX_DEVICES];

#define VRAM_STATE() VramState *state = &states[gpu_device_ordinal(device)]
#define control_arena state->control_arena
#define device_arena state->device_arena
#define free_extents state->free_extents
#define control_free_extents state->control_free_extents
#define free_extent_count state->free_extent_count
#define control_free_extent_count state->control_free_extent_count
#define device_start state->device_start
#define device_live_bytes state->device_live_bytes
#define control_live_bytes state->control_live_bytes
#define vram_lock state->lock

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

static u64 extent_alloc(VramExtent *extents, u32 *count, u32 limit,
                        u64 size, u64 alignment)
{
    for (u32 index = 0; index < *count; index++) {
        u64 start = align_up_u64(extents[index].offset, alignment);
        u64 prefix;
        u64 suffix;

        if (start == VRAM_ALLOC_FAIL || start < extents[index].offset) {
            continue;
        }
        prefix = start - extents[index].offset;
        if (prefix > extents[index].size ||
            size > extents[index].size - prefix) {
            continue;
        }
        suffix = extents[index].size - prefix - size;
        if (prefix && suffix) {
            if (*count == limit) {
                continue;
            }
            extents[*count] = (VramExtent) {
                .offset = start + size,
                .size = suffix,
            };
            (*count)++;
            extents[index].size = prefix;
        } else if (prefix) {
            extents[index].size = prefix;
        } else if (suffix) {
            extents[index].offset = start + size;
            extents[index].size = suffix;
        } else {
            extents[index] = extents[--(*count)];
        }
        return start;
    }
    return VRAM_ALLOC_FAIL;
}

static int extent_free(VramExtent *extents, u32 *count, u32 limit,
                       u64 offset, u64 size)
{
    for (u32 index = 0; index < *count; index++) {
        u64 begin = extents[index].offset;
        u64 end = begin + extents[index].size;

        if (offset < end && begin < offset + size) {
            return -1;
        }
    }
    if (*count == limit) {
        return -1;
    }
    extents[(*count)++] = (VramExtent) { .offset = offset, .size = size };
    for (u32 left = 0; left < *count; left++) {
        for (u32 right = left + 1; right < *count; right++) {
            u64 left_end = extents[left].offset + extents[left].size;
            u64 right_end = extents[right].offset + extents[right].size;

            if (left_end == extents[right].offset) {
                extents[left].size += extents[right].size;
            } else if (right_end == extents[left].offset) {
                extents[left].offset = extents[right].offset;
                extents[left].size += extents[right].size;
            } else {
                continue;
            }
            extents[right] = extents[--(*count)];
            right = left;
        }
    }
    return 0;
}

int vram_init(GpuDevice *device, u64 vram_size, u64 zone_b_start)
{
    VRAM_STATE();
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
    control_free_extent_count = 0;
    device_live_bytes = 0;
    control_live_bytes = 0;
    return 0;
}

u64 vram_alloc_ctrl(GpuDevice *device, size_t size)
{
    return vram_alloc_ctrl_aligned(device, size, 16);
}

u64 vram_alloc_ctrl_aligned(GpuDevice *device, size_t size, u64 alignment)
{
    VRAM_STATE();
    reg_t flags = spin_lock_irqsave(&vram_lock);
    u64 offset = extent_alloc(control_free_extents,
                              &control_free_extent_count,
                              VRAM_CTRL_FREE_EXTENTS, size, alignment);

    if (offset == VRAM_ALLOC_FAIL) {
        offset = arena_alloc(&control_arena, size, alignment);
    }
    if (offset != VRAM_ALLOC_FAIL) {
        control_live_bytes += size;
    }
    spin_unlock_irqrestore(&vram_lock, flags);
    return offset;
}

int vram_free_ctrl(GpuDevice *device, u64 offset, size_t size)
{
    VRAM_STATE();
    reg_t flags = spin_lock_irqsave(&vram_lock);
    int status;

    if (!size || offset < 2ULL * 1024 * 1024 ||
        offset > control_arena.next || size > control_arena.next - offset ||
        size > control_live_bytes) {
        spin_unlock_irqrestore(&vram_lock, flags);
        return -1;
    }
    status = extent_free(control_free_extents, &control_free_extent_count,
                         VRAM_CTRL_FREE_EXTENTS, offset, size);
    if (!status) {
        control_live_bytes -= size;
    }
    spin_unlock_irqrestore(&vram_lock, flags);
    return status;
}

u64 vram_alloc(GpuDevice *device, size_t size)
{
    VRAM_STATE();
    u64 rounded = align_up_u64(size, VRAM_DEV_ALIGN);
    reg_t flags;
    u64 offset;

    if (rounded == VRAM_ALLOC_FAIL) {
        return VRAM_ALLOC_FAIL;
    }
    flags = spin_lock_irqsave(&vram_lock);
    offset = extent_alloc(free_extents, &free_extent_count,
                          VRAM_FREE_EXTENTS, rounded, VRAM_DEV_ALIGN);
    if (offset == VRAM_ALLOC_FAIL) {
        offset = arena_alloc(&device_arena, rounded, VRAM_DEV_ALIGN);
    }
    if (offset != VRAM_ALLOC_FAIL) {
        device_live_bytes += rounded;
    }
    spin_unlock_irqrestore(&vram_lock, flags);
    return offset;
}

int vram_free(GpuDevice *device, u64 offset, size_t size)
{
    VRAM_STATE();
    u64 rounded = align_up_u64(size, VRAM_DEV_ALIGN);
    reg_t flags = spin_lock_irqsave(&vram_lock);
    int status;

    if ((offset & (VRAM_DEV_ALIGN - 1)) || !size ||
        rounded == VRAM_ALLOC_FAIL || offset < device_start ||
        offset > device_arena.next || rounded > device_arena.next - offset ||
        rounded > device_live_bytes) {
        spin_unlock_irqrestore(&vram_lock, flags);
        return -1;
    }
    status = extent_free(free_extents, &free_extent_count,
                         VRAM_FREE_EXTENTS, offset, rounded);
    if (!status) {
        device_live_bytes -= rounded;
    }
    spin_unlock_irqrestore(&vram_lock, flags);
    return status;
}

u64 vram_device_live_bytes(GpuDevice *device)
{
    VRAM_STATE();
    reg_t flags = spin_lock_irqsave(&vram_lock);
    u64 value = device_live_bytes;

    spin_unlock_irqrestore(&vram_lock, flags);
    return value;
}

u64 vram_control_live_bytes(GpuDevice *device)
{
    VRAM_STATE();
    reg_t flags = spin_lock_irqsave(&vram_lock);
    u64 value = control_live_bytes;

    spin_unlock_irqrestore(&vram_lock, flags);
    return value;
}

void vram_selftest(GpuDevice *device)
{
    VRAM_STATE();
    u64 control_a = vram_alloc_ctrl(device, 1);
    u64 control_b = vram_alloc_ctrl(device, 17);
    u64 device_a = vram_alloc(device, 1);
    u64 device_b;

    if (control_a == VRAM_ALLOC_FAIL || control_b == VRAM_ALLOC_FAIL ||
        device_a == VRAM_ALLOC_FAIL || (control_a & 15) ||
        (control_b & 15) || (device_a & (VRAM_DEV_ALIGN - 1))) {
        panic("VRAM arena selftest failed");
    }
    if (vram_free(device, device_a, 1) != 0 ||
        (device_b = vram_alloc(device, 1)) != device_a) {
        panic("VRAM free/reuse selftest failed");
    }

    printk("VRAM ARENA PASS ctrl=%lx,%lx dev=%lx reuse=%lx\n",
           control_a, control_b, device_a, device_b);
}
