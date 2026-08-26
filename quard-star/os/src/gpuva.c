#include <timeros/os.h>
#include <timeros/gpuva.h>
#include <timeros/gpgpu_abi.h>

#define GPUVA_BASE  0x40000000ULL
#define GPUVA_LIMIT (1ULL << 32)

static u64 max_u64(u64 left, u64 right)
{
    return left > right ? left : right;
}

static u64 align_up(u64 value, u64 alignment)
{
    if (!alignment || (alignment & (alignment - 1)) ||
        value > ~(u64)0 - (alignment - 1)) {
        return ~(u64)0;
    }
    return (value + alignment - 1) & ~(alignment - 1);
}

static void pull(TgpuVaSpace *space, int node)
{
    TgpuVma *vma;

    if (node < 0) {
        return;
    }
    vma = &space->nodes[node];
    vma->max_end = vma->end;
    if (vma->left >= 0) {
        vma->max_end = max_u64(vma->max_end,
                               space->nodes[vma->left].max_end);
    }
    if (vma->right >= 0) {
        vma->max_end = max_u64(vma->max_end,
                               space->nodes[vma->right].max_end);
    }
}

static int rotate_right(TgpuVaSpace *space, int root)
{
    int next = space->nodes[root].left;

    space->nodes[root].left = space->nodes[next].right;
    space->nodes[next].right = root;
    pull(space, root);
    pull(space, next);
    return next;
}

static int rotate_left(TgpuVaSpace *space, int root)
{
    int next = space->nodes[root].right;

    space->nodes[root].right = space->nodes[next].left;
    space->nodes[next].left = root;
    pull(space, root);
    pull(space, next);
    return next;
}

static int insert_node(TgpuVaSpace *space, int root, int node)
{
    if (root < 0) {
        pull(space, node);
        return node;
    }
    if (space->nodes[node].start < space->nodes[root].start) {
        space->nodes[root].left = insert_node(space,
                                              space->nodes[root].left,
                                              node);
        if (space->nodes[space->nodes[root].left].priority <
            space->nodes[root].priority) {
            root = rotate_right(space, root);
        }
    } else {
        space->nodes[root].right = insert_node(space,
                                               space->nodes[root].right,
                                               node);
        if (space->nodes[space->nodes[root].right].priority <
            space->nodes[root].priority) {
            root = rotate_left(space, root);
        }
    }
    pull(space, root);
    return root;
}

static int erase_node(TgpuVaSpace *space, int root, u64 start)
{
    if (root < 0) {
        return -1;
    }
    if (start < space->nodes[root].start) {
        space->nodes[root].left = erase_node(space,
                                             space->nodes[root].left,
                                             start);
    } else if (start > space->nodes[root].start) {
        space->nodes[root].right = erase_node(space,
                                              space->nodes[root].right,
                                              start);
    } else if (space->nodes[root].left < 0) {
        return space->nodes[root].right;
    } else if (space->nodes[root].right < 0) {
        return space->nodes[root].left;
    } else if (space->nodes[space->nodes[root].left].priority <
               space->nodes[space->nodes[root].right].priority) {
        root = rotate_right(space, root);
        space->nodes[root].right = erase_node(space,
                                              space->nodes[root].right,
                                              start);
    } else {
        root = rotate_left(space, root);
        space->nodes[root].left = erase_node(space,
                                             space->nodes[root].left,
                                             start);
    }
    pull(space, root);
    return root;
}

static int alloc_node(TgpuVaSpace *space)
{
    for (u32 index = 0; index < TGPU_MAX_VMAS; index++) {
        if (!space->nodes[index].active) {
            u32 value = space->priority_seed += 0x9e3779b9U;

            value ^= value >> 16;
            value *= 0x7feb352dU;
            value ^= value >> 15;
            memset(&space->nodes[index], 0, sizeof(space->nodes[index]));
            space->nodes[index].active = true;
            space->nodes[index].left = -1;
            space->nodes[index].right = -1;
            space->nodes[index].priority = value ? value : 1;
            space->node_count++;
            return index;
        }
    }
    return -1;
}

static void free_node(TgpuVaSpace *space, int node)
{
    space->nodes[node].active = false;
    space->nodes[node].left = -1;
    space->nodes[node].right = -1;
    space->node_count--;
}

static int find_start(const TgpuVaSpace *space, u64 start)
{
    int node = space->root;

    while (node >= 0) {
        if (start < space->nodes[node].start) {
            node = space->nodes[node].left;
        } else if (start > space->nodes[node].start) {
            node = space->nodes[node].right;
        } else {
            return node;
        }
    }
    return -1;
}

static int find_overlap(const TgpuVaSpace *space, u64 start, u64 end)
{
    int node = space->root;

    while (node >= 0) {
        const TgpuVma *vma = &space->nodes[node];

        if (vma->left >= 0 &&
            space->nodes[vma->left].max_end > start) {
            node = vma->left;
        } else if (vma->start < end && start < vma->end) {
            return node;
        } else {
            node = vma->right;
        }
    }
    return -1;
}

const TgpuVma *gpuva_lookup(const TgpuVaSpace *space, u64 address)
{
    int node = find_overlap(space, address, address + 1);

    return node < 0 ? NULL : &space->nodes[node];
}

static int split_at(TgpuVaSpace *space, u64 address)
{
    int left = find_overlap(space, address, address + 1);
    int right;
    TgpuVma copy;

    if (left < 0 || address == space->nodes[left].start ||
        address == space->nodes[left].end) {
        return TGPU_SUCCESS;
    }
    right = alloc_node(space);
    if (right < 0) {
        return TGPU_ERROR_NO_MEMORY;
    }
    copy = space->nodes[left];
    space->root = erase_node(space, space->root, copy.start);
    space->nodes[left].end = address;
    space->nodes[left].left = -1;
    space->nodes[left].right = -1;
    space->nodes[right] = copy;
    space->nodes[right].active = true;
    space->nodes[right].start = address;
    space->nodes[right].physical = copy.memory
        ? copy.physical + address - copy.start : 0;
    space->nodes[right].left = -1;
    space->nodes[right].right = -1;
    space->nodes[right].priority ^= 0xa5a5a5a5U;
    space->root = insert_node(space, space->root, left);
    space->root = insert_node(space, space->root, right);
    space->split_count++;
    return TGPU_SUCCESS;
}

static bool mergeable(const TgpuVma *left, const TgpuVma *right)
{
    return left->end == right->start &&
        left->reservation == right->reservation &&
        left->memory == right->memory &&
        left->permissions == right->permissions &&
        (!left->memory || left->physical + left->end - left->start ==
                          right->physical);
}

static void merge_all(TgpuVaSpace *space)
{
    bool changed;

    do {
        changed = false;
        for (u32 left = 0; left < TGPU_MAX_VMAS && !changed; left++) {
            if (!space->nodes[left].active) {
                continue;
            }
            int right = find_start(space, space->nodes[left].end);
            if (right >= 0 && mergeable(&space->nodes[left],
                                        &space->nodes[right])) {
                u64 left_start = space->nodes[left].start;
                u64 right_start = space->nodes[right].start;
                u64 end = space->nodes[right].end;

                space->root = erase_node(space, space->root, left_start);
                space->root = erase_node(space, space->root, right_start);
                space->nodes[left].end = end;
                space->nodes[left].left = -1;
                space->nodes[left].right = -1;
                free_node(space, right);
                space->root = insert_node(space, space->root, left);
                space->merge_count++;
                changed = true;
            }
        }
    } while (changed);
}

void gpuva_init(TgpuVaSpace *space)
{
    memset(space, 0, sizeof(*space));
    space->root = -1;
    space->priority_seed = 0x47505641U;
    for (u32 index = 0; index < TGPU_MAX_VMAS; index++) {
        space->nodes[index].left = -1;
        space->nodes[index].right = -1;
    }
}

int gpuva_reserve(TgpuVaSpace *space, u64 *address, u64 size,
                  u64 alignment, u32 reservation, bool fixed)
{
    u64 start;
    int node;

    size = align_up(size, GPGPU_VM_PAGE_SIZE);
    if (!space || !address || !reservation || !size ||
        size == ~(u64)0 || !alignment ||
        alignment < GPGPU_VM_PAGE_SIZE ||
        (alignment & (alignment - 1))) {
        return TGPU_ERROR_INVALID;
    }
    if (fixed) {
        start = *address;
        if ((start & (alignment - 1)) || start < GPUVA_BASE ||
            start >= GPUVA_LIMIT || size > GPUVA_LIMIT - start) {
            return TGPU_ERROR_INVALID;
        }
        if (find_overlap(space, start, start + size) >= 0) {
            return TGPU_ERROR_BUSY;
        }
    } else {
        start = align_up(GPUVA_BASE, alignment);
        while (start < GPUVA_LIMIT && size <= GPUVA_LIMIT - start) {
            int overlap = find_overlap(space, start, start + size);
            if (overlap < 0) {
                break;
            }
            start = align_up(space->nodes[overlap].end, alignment);
        }
        if (start == ~(u64)0 || start >= GPUVA_LIMIT ||
            size > GPUVA_LIMIT - start) {
            return TGPU_ERROR_NO_MEMORY;
        }
    }
    node = alloc_node(space);
    if (node < 0) {
        return TGPU_ERROR_NO_MEMORY;
    }
    space->nodes[node].reservation = reservation;
    space->nodes[node].start = start;
    space->nodes[node].end = start + size;
    space->root = insert_node(space, space->root, node);
    *address = start;
    return TGPU_SUCCESS;
}

int gpuva_release(TgpuVaSpace *space, u32 reservation)
{
    bool found = false;

    for (u32 index = 0; index < TGPU_MAX_VMAS; index++) {
        TgpuVma *vma = &space->nodes[index];

        if (vma->active && vma->reservation == reservation) {
            found = true;
            if (vma->memory) {
                return TGPU_ERROR_BUSY;
            }
        }
    }
    if (!found) {
        return TGPU_ERROR_INVALID;
    }
    for (u32 index = 0; index < TGPU_MAX_VMAS; index++) {
        TgpuVma *vma = &space->nodes[index];

        if (vma->active && vma->reservation == reservation) {
            space->root = erase_node(space, space->root, vma->start);
            free_node(space, index);
        }
    }
    return TGPU_SUCCESS;
}

static int prepare_range(TgpuVaSpace *space, u64 address, u64 size,
                         u32 *reservation)
{
    u64 end;
    int status;
    int node;
    u64 cursor;

    if (!size || (address & GPGPU_VM_PAGE_MASK) ||
        (size & GPGPU_VM_PAGE_MASK) || address >= GPUVA_LIMIT ||
        size > GPUVA_LIMIT - address) {
        return TGPU_ERROR_INVALID;
    }
    end = address + size;
    status = split_at(space, address);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    status = split_at(space, end);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    node = find_start(space, address);
    if (node < 0) {
        return TGPU_ERROR_INVALID;
    }
    *reservation = space->nodes[node].reservation;
    cursor = address;
    while (cursor < end) {
        node = find_start(space, cursor);
        if (node < 0 || space->nodes[node].reservation != *reservation ||
            space->nodes[node].end > end) {
            return TGPU_ERROR_INVALID;
        }
        cursor = space->nodes[node].end;
    }
    return cursor == end ? TGPU_SUCCESS : TGPU_ERROR_INVALID;
}

int gpuva_map(TgpuVaSpace *space, u64 address, u64 size, u32 memory,
              u64 physical, u32 permissions)
{
    u32 reservation;
    u64 cursor;
    int status;

    if (!memory || !permissions ||
        (permissions & ~TGPU_VM_PERMISSION_MASK) ||
        (physical & GPGPU_VM_PAGE_MASK)) {
        return TGPU_ERROR_INVALID;
    }
    status = prepare_range(space, address, size, &reservation);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    for (cursor = address; cursor < address + size;) {
        int node = find_start(space, cursor);
        if (space->nodes[node].memory) {
            return TGPU_ERROR_BUSY;
        }
        cursor = space->nodes[node].end;
    }
    for (cursor = address; cursor < address + size;) {
        int node = find_start(space, cursor);
        space->nodes[node].memory = memory;
        space->nodes[node].permissions = permissions;
        space->nodes[node].physical = physical + cursor - address;
        cursor = space->nodes[node].end;
    }
    merge_all(space);
    return TGPU_SUCCESS;
}

int gpuva_unmap(TgpuVaSpace *space, u64 address, u64 size)
{
    u32 reservation;
    u64 cursor;
    int status = prepare_range(space, address, size, &reservation);

    if (status != TGPU_SUCCESS) {
        return status;
    }
    for (cursor = address; cursor < address + size;) {
        int node = find_start(space, cursor);
        if (!space->nodes[node].memory) {
            return TGPU_ERROR_INVALID;
        }
        cursor = space->nodes[node].end;
    }
    for (cursor = address; cursor < address + size;) {
        int node = find_start(space, cursor);
        space->nodes[node].memory = 0;
        space->nodes[node].permissions = 0;
        space->nodes[node].physical = 0;
        cursor = space->nodes[node].end;
    }
    merge_all(space);
    return TGPU_SUCCESS;
}

int gpuva_protect(TgpuVaSpace *space, u64 address, u64 size,
                  u32 permissions)
{
    u32 reservation;
    u64 cursor;
    int status;

    if (!permissions || (permissions & ~TGPU_VM_PERMISSION_MASK)) {
        return TGPU_ERROR_INVALID;
    }
    status = prepare_range(space, address, size, &reservation);
    if (status != TGPU_SUCCESS) {
        return status;
    }
    for (cursor = address; cursor < address + size;) {
        int node = find_start(space, cursor);
        if (!space->nodes[node].memory) {
            return TGPU_ERROR_INVALID;
        }
        cursor = space->nodes[node].end;
    }
    for (cursor = address; cursor < address + size;) {
        int node = find_start(space, cursor);
        space->nodes[node].permissions = permissions;
        cursor = space->nodes[node].end;
    }
    merge_all(space);
    return TGPU_SUCCESS;
}

u32 gpuva_memory_refs(const TgpuVaSpace *space, u32 memory)
{
    u32 refs = 0;

    for (u32 index = 0; index < TGPU_MAX_VMAS; index++) {
        if (space->nodes[index].active &&
            space->nodes[index].memory == memory) {
            refs++;
        }
    }
    return refs;
}

static bool validate_node(const TgpuVaSpace *space, int node,
                          u64 lower, u64 upper, u32 *count, u64 *max_end)
{
    const TgpuVma *vma;
    u64 left_max = 0;
    u64 right_max = 0;

    if (node < 0) {
        *max_end = 0;
        return true;
    }
    vma = &space->nodes[node];
    if (!vma->active || vma->start < lower || vma->start >= upper ||
        vma->start >= vma->end ||
        !validate_node(space, vma->left, lower, vma->start,
                       count, &left_max) ||
        !validate_node(space, vma->right, vma->end, upper,
                       count, &right_max)) {
        return false;
    }
    *max_end = max_u64(vma->end, max_u64(left_max, right_max));
    (*count)++;
    return vma->max_end == *max_end;
}

bool gpuva_validate(const TgpuVaSpace *space)
{
    u32 count = 0;
    u64 max_end;

    return space && validate_node(space, space->root, 0, ~(u64)0,
                                  &count, &max_end) &&
        count == space->node_count;
}

void gpuva_selftest(void)
{
    static TgpuVaSpace test_space;
    static TgpuVaSpace reserve_space;
    static bool reservation_active[32];
    u64 address = 0;
    u64 rng = 0x6a09e667f3bcc909ULL;
    const u32 reservation = 0x101;
    const u32 memory = 0x201;
    u32 reserve_count = 0;
    u32 release_count = 0;

    gpuva_init(&test_space);
    gpuva_init(&reserve_space);
    if (gpuva_reserve(&test_space, &address,
                      128 * GPGPU_VM_PAGE_SIZE,
                      GPGPU_VM_PAGE_SIZE, reservation, false) !=
        TGPU_SUCCESS) {
        panic("GPUVA reserve selftest failed");
    }
    for (u32 iteration = 0; iteration < 100000; iteration++) {
        u32 active = 0;
        u32 chosen;
        TgpuVma *vma;
        u64 start;
        u64 size;
        int status;

        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        chosen = (u32)(rng % test_space.node_count);
        vma = NULL;
        for (u32 index = 0; index < TGPU_MAX_VMAS; index++) {
            if (test_space.nodes[index].active && active++ == chosen) {
                vma = &test_space.nodes[index];
                break;
            }
        }
        if (!vma) {
            panic("GPUVA random node selftest failed");
        }
        start = vma->start;
        size = vma->end - vma->start;
        if (size > GPGPU_VM_PAGE_SIZE) {
            u64 pages = size / GPGPU_VM_PAGE_SIZE;
            u64 page = (rng >> 32) % pages;
            start += page * GPGPU_VM_PAGE_SIZE;
            size = GPGPU_VM_PAGE_SIZE;
        }
        if (!vma->memory) {
            status = gpuva_map(&test_space, start, size, memory,
                               0x10000000ULL + (start - address),
                               TGPU_VM_READ | TGPU_VM_WRITE);
        } else if (rng & 1) {
            status = gpuva_protect(&test_space, start, size,
                                   (rng & 2) ? TGPU_VM_READ :
                                   (TGPU_VM_READ | TGPU_VM_WRITE));
        } else {
            status = gpuva_unmap(&test_space, start, size);
        }
        if (status != TGPU_SUCCESS ||
            ((iteration & 0xff) == 0 && !gpuva_validate(&test_space))) {
            panic("GPUVA random operation selftest failed");
        }

        /* In parallel, exercise first-fit hole reuse with multiple live
         * reservations.  A stable per-slot handle keeps releases exact while
         * the randomized sizes continuously reshape the free address gaps. */
        u32 slot = (u32)((rng >> 8) % 32);
        u32 handle = 0x1000U + slot;
        if (reservation_active[slot]) {
            status = gpuva_release(&reserve_space, handle);
            if (status == TGPU_SUCCESS) {
                reservation_active[slot] = false;
                release_count++;
            }
        } else {
            u64 reserve_address = 0;
            u64 reserve_size = (((rng >> 24) & 3) + 1) *
                               GPGPU_VM_PAGE_SIZE;

            status = gpuva_reserve(&reserve_space, &reserve_address,
                                   reserve_size, GPGPU_VM_PAGE_SIZE,
                                   handle, false);
            if (status == TGPU_SUCCESS) {
                reservation_active[slot] = true;
                reserve_count++;
            }
        }
        if (status != TGPU_SUCCESS ||
            ((iteration & 0xff) == 0 &&
             !gpuva_validate(&reserve_space))) {
            panic("GPUVA random reservation selftest failed");
        }
    }
    for (u32 index = 0; index < TGPU_MAX_VMAS; index++) {
        if (test_space.nodes[index].active && test_space.nodes[index].memory &&
            gpuva_unmap(&test_space, test_space.nodes[index].start,
                        test_space.nodes[index].end -
                        test_space.nodes[index].start) != TGPU_SUCCESS) {
            panic("GPUVA cleanup selftest failed");
        }
    }
    if (!gpuva_validate(&test_space) || test_space.node_count != 1 ||
        gpuva_release(&test_space, reservation) != TGPU_SUCCESS ||
        test_space.node_count || gpuva_reserve(&test_space, &address,
            GPGPU_VM_PAGE_SIZE, GPGPU_VM_PAGE_SIZE, reservation, true) !=
            TGPU_SUCCESS) {
        panic("GPUVA reuse selftest failed");
    }
    for (u32 slot = 0; slot < 32; slot++) {
        if (reservation_active[slot] &&
            gpuva_release(&reserve_space, 0x1000U + slot) !=
                TGPU_SUCCESS) {
            panic("GPUVA reservation cleanup selftest failed");
        }
    }
    if (!gpuva_validate(&reserve_space) || reserve_space.node_count) {
        panic("GPUVA reservation leak selftest failed");
    }
    printk("GPUVA RANDOM PASS operations=100000 reserves=%d releases=%d "
           "splits=%lx merges=%lx nodes=%d reuse=%lx\n", reserve_count,
           release_count, test_space.split_count, test_space.merge_count,
           test_space.node_count, address);
}
