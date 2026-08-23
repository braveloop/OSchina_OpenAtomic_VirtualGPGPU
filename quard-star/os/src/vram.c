#include <timeros/os.h>
#include <timeros/vram.h>

typedef struct {
    u64 next;
    u64 end;
} VramArena;

static VramArena control_arena;
static VramArena device_arena;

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

    control_arena.next = 0x1000;
    control_arena.end = VRAM_CTRL_SIZE;
    device_arena.next = zone_b_start;
    device_arena.end = vram_size;
    return 0;
}

u64 vram_alloc_ctrl(size_t size)
{
    return arena_alloc(&control_arena, size, 16);
}

u64 vram_alloc(size_t size)
{
    return arena_alloc(&device_arena, size, VRAM_DEV_ALIGN);
}

void vram_selftest(void)
{
    u64 control_a = vram_alloc_ctrl(1);
    u64 control_b = vram_alloc_ctrl(17);
    u64 device_a = vram_alloc(1);

    if (control_a == VRAM_ALLOC_FAIL || control_b == VRAM_ALLOC_FAIL ||
        device_a == VRAM_ALLOC_FAIL || (control_a & 15) ||
        (control_b & 15) || (device_a & (VRAM_DEV_ALIGN - 1))) {
        panic("VRAM arena selftest failed");
    }

    printk("VRAM ARENA PASS ctrl=%lx,%lx dev=%lx\n",
           control_a, control_b, device_a);
}
